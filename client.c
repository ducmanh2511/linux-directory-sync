#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define SYNC_PATH_MAX 4095
#define SYNC_HASH_SIZE 32
#define SYNC_BUFFER_SIZE 65536
#define SYNC_FILE_MAX (UINT64_C(1024) * 1024 * 1024)
#define SYNC_TOKEN_MAX 256
#define SYNC_CONNECT_TIMEOUT 10
enum command
{
    CMD_MKDIR = 1,
    CMD_CHECK = 2,
    CMD_PUT = 3,
    CMD_QUIT = 4,
    CMD_GET = 5,
    CMD_LS = 6,
    CMD_TREE = 7,
    CMD_AUTH = 8
};

/* Giới hạn số mục server được gửi trong một lần clone, tránh dùng hết bộ nhớ. */
#define SYNC_TREE_MAX 1000000u

enum status
{
    ST_OK = 0,
    ST_READY = 1,
    ST_SAME = 2,
    ST_NEED = 3,
    ST_ERROR = 4
};

#define RESPONSE_FLAG 0x8000u
/* Cấu trúc dùng trong chương trình. Không gửi thẳng struct qua mạng. */
struct header
{
    uint16_t type;
    uint32_t status;
    uint32_t length;
};

struct request
{
    char path[SYNC_PATH_MAX + 1];
    uint64_t size;
    unsigned char hash[SYNC_HASH_SIZE];
};

struct sync_stats
{
    unsigned checked;
    unsigned sent;
    unsigned same;
    unsigned directories;
    unsigned skipped;
    unsigned failed;
};

struct clone_stats
{
    unsigned received;
    unsigned same;
    unsigned directories;
    unsigned failed;
};

/* Một mục server gửi về cho lệnh clone: 'd' là thư mục, 'f' là tệp. */
struct tree_entry
{
    char kind;
    char *path;
};

struct tree_list
{
    struct tree_entry *items;
    size_t count;
    size_t capacity;
};

static void put16(unsigned char *cursor, uint16_t value)
{
    value = htons(value);
    memcpy(cursor, &value, 2);
}

static void put32(unsigned char *cursor, uint32_t value)
{
    value = htonl(value);
    memcpy(cursor, &value, 4);
}

static uint16_t get16(const unsigned char *cursor)
{
    uint16_t value;
    memcpy(&value, cursor, 2);
    return ntohs(value);
}

static uint32_t get32(const unsigned char *cursor)
{
    uint32_t value;
    memcpy(&value, cursor, 4);
    return ntohl(value);
}

/* Tách số 64 bit thành 8 byte theo thứ tự thống nhất trên mạng. */
static void put64(unsigned char *cursor, uint64_t value)
{
    for (int i = 7; i >= 0; --i)
    {
        cursor[i] = (unsigned char) value;
        value >>= 8;
    }
}

static uint64_t get64(const unsigned char *cursor)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
    {
        value = (value << 8) | cursor[i];
    }
    return value;
}

/* Gửi hết dữ liệu, kể cả khi một lần send chưa gửi đủ. */
static int send_all(int fd, const void *data, size_t length)
{
    const unsigned char *cursor = data;
    while (length)
    {
        ssize_t count = send(fd, cursor, length, MSG_NOSIGNAL);
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (count == 0)
        {
            errno = EPIPE;
            return -1;
        }
        cursor += count;
        length -= (size_t) count;
    }
    return 0;
}

/* Đọc đủ số byte cần dùng. EOF giữa chừng được xem là lỗi. */
static int recv_exact(int fd, void *data, size_t length)
{
    unsigned char *cursor = data;
    size_t done = 0;
    while (done < length)
    {
        ssize_t count = recv(fd, cursor + done, length - done, 0);
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (count == 0)
        {
            if (done)
            {
                errno = ECONNRESET;
                return -1;
            }
            return 0;
        }
        done += (size_t) count;
    }
    return 1;
}

static int send_header(int fd, const struct header *header)
{
    /* Ghi từng trường để không phụ thuộc cách compiler bố trí struct. */
    unsigned char raw[16];
    memcpy(raw, "FSYN", 4);
    put16(raw + 4, 1);
    put16(raw + 6, header->type);
    put32(raw + 8, header->status);
    put32(raw + 12, header->length);
    return send_all(fd, raw, sizeof raw);
}

static int recv_header(int fd, struct header *header)
{
    unsigned char raw[16];
    int return_code = recv_exact(fd, raw, sizeof raw);
    if (return_code != 1)
    {
        return return_code;
    }
    if (memcmp(raw, "FSYN", 4) || get16(raw + 4) != 1)
    {
        errno = EPROTO;
        return -1;
    }
    header->type = get16(raw + 6);
    header->status = get32(raw + 8);
    header->length = get32(raw + 12);
    return 1;
}

/* Chỉ chấp nhận đường dẫn tương đối nằm trong thư mục đồng bộ. */
static int valid_path(const char *path)
{
    size_t length = strlen(path);
    if (!length || length > SYNC_PATH_MAX || path[0] == '/')
    {
        return 0;
    }
    const char *cursor = path;
    while (* cursor)
    {
        const char *end = strchr(cursor, '/');
        size_t count;
        if (end != NULL)
        {
            count = (size_t)(end - cursor);
        }
        else
        {
            count = strlen(cursor);
        }
        if (!count || (count == 1 && cursor[0] == '.') || (count == 2 && !memcmp(cursor, "..", 2)) ||
            (count == 9 && !memcmp(cursor, ".sync_tmp", 9)))
        {
            return 0;
        }
        if (!end)
        {
            break;
        }
        cursor = end + 1;
        if (!* cursor)
        {
            return 0;
        }
    }
    return 1;
}

static int send_request(int fd, uint16_t command, const struct request *request)
{
    unsigned char metadata[4 + SYNC_PATH_MAX + 8 + SYNC_HASH_SIZE];
    uint32_t length = 0;
    if (command != CMD_QUIT && command != CMD_LS)
    {
        if (!request || !valid_path(request->path))
        {
            errno = EINVAL;
            return -1;
        }
        uint32_t count = (uint32_t) strlen(request->path);
        put32(metadata, count);
        memcpy(metadata + 4, request->path, count);
        length = 4 + count;
        if (command == CMD_CHECK || command == CMD_PUT || command == CMD_GET)
        {
            put64(metadata + length, request->size);
            length += 8;
            memcpy(metadata + length, request->hash, SYNC_HASH_SIZE);
            length += SYNC_HASH_SIZE;
        }
        else if (command != CMD_MKDIR && command != CMD_TREE)
        {
            errno = EINVAL;
            return -1;
        }
    }
    struct header header =
    {
        command, 0, length
    };
    if (send_header(fd, &header) < 0)
    {
        return -1;
    }
    return send_all(fd, metadata, length);
}

static int recv_status(int fd, uint16_t command, uint32_t * status)
{
    struct header header;
    if (recv_header(fd, &header) != 1)
    {
        return -1;
    }
    if (header.type != (RESPONSE_FLAG | command) || header.length || header.status > ST_ERROR)
    {
        errno = EPROTO;
        return -1;
    }
    * status = header.status;
    return 0;
}

static int parse_port(const char *text, uint16_t * port)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (!* text || * end || errno || value < 1 || value > 65535)
    {
        return -1;
    }
    * port = (uint16_t) value;
    return 0;
}

/* Tính SHA-256 từ đầu tệp. Mỗi lần gọi có vùng tính hash riêng. */
static int hash_fd(int fd, unsigned char result[SYNC_HASH_SIZE])
{
    if (lseek(fd, 0, SEEK_SET) < 0)
    {
        return -1;
    }
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context)
    {
        errno = ENOMEM;
        return -1;
    }
    unsigned char buffer[SYNC_BUFFER_SIZE];
    unsigned int length = 0;
    int return_code = -1;
    if (EVP_DigestInit_ex(context, EVP_sha256(), NULL) != 1)
    {
        errno = EIO;
        goto out;
    }
    for (;;)
    {
        ssize_t count = read(fd, buffer, sizeof buffer);
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            goto out;
        }
        if (count == 0)
        {
            break;
        }
        if (EVP_DigestUpdate(context, buffer, (size_t) count) != 1)
        {
            errno = EIO;
            goto out;
        }
    }
    if (EVP_DigestFinal_ex(context, result, &length) != 1 || length != SYNC_HASH_SIZE)
    {
        errno = EIO;
        goto out;
    }
    return_code = 0;
out:
    EVP_MD_CTX_free(context);
    return return_code;
}

/* Kiểm tra các dấu hiệu cho thấy tệp vừa bị thay đổi. */
static int unchanged(const struct stat *before, const struct stat *after)
{
    return before->st_size == after->st_size &&
           before->st_mtim.tv_sec == after->st_mtim.tv_sec &&
           before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
           before->st_ctim.tv_sec == after->st_ctim.tv_sec &&
           before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
}

/* Kiểm tra một tệp; chỉ gửi nội dung khi server cần. */
static int sync_file(int socket_fd, int directory_fd, const char *filename, const char *relative_path,
    struct sync_stats *stats)
{
    struct request request =
    {
        0
    };
    struct stat before_info, after_info;
    uint32_t status;
    int fd = openat(directory_fd, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
    {
        goto local_error;
    }
    if (fstat(fd, &before_info) < 0)
    {
        goto file_error;
    }
    if (!S_ISREG(before_info.st_mode) || before_info.st_size < 0 || (uint64_t) before_info.st_size > SYNC_FILE_MAX)
    {
        errno = EINVAL;
        goto file_error;
    }
    strcpy(request.path, relative_path);
    request.size = (uint64_t) before_info.st_size;
    if (hash_fd(fd, request.hash) < 0 || fstat(fd, &after_info) < 0)
    {
        goto file_error;
    }
    if (!unchanged(&before_info, &after_info))
    {
        errno = EAGAIN;
        goto file_error;
    }
    ++stats->checked;
    if (send_request(socket_fd, CMD_CHECK, &request) < 0 || recv_status(socket_fd, CMD_CHECK, &status) < 0)
    {
        goto network_error;
    }
    if (status == ST_SAME)
    {
        printf("SAME %s\n", relative_path);
        ++stats->same;
        close(fd);
        return 0;
    }
    if (status == ST_ERROR)
    {
        errno = EIO;
        goto file_error;
    }
    if (status != ST_NEED)
    {
        errno = EPROTO;
        goto network_error;
    }
    if (lseek(fd, 0, SEEK_SET) < 0)
    {
        goto file_error;
    }
    if (send_request(socket_fd, CMD_PUT, &request) < 0 || recv_status(socket_fd, CMD_PUT, &status) < 0)
    {
        goto network_error;
    }
    if (status == ST_ERROR)
    {
        errno = EIO;
        goto file_error;
    }
    if (status != ST_READY)
    {
        errno = EPROTO;
        goto network_error;
    }
    unsigned char buffer[SYNC_BUFFER_SIZE];
    uint64_t remaining = request.size;
    while (remaining)
    {
        size_t want = sizeof buffer;
        if (remaining < sizeof buffer)
        {
            want = (size_t)remaining;
        }
        ssize_t bytes_read = read(fd, buffer, want);
        if (bytes_read < 0 && errno == EINTR)
        {
            continue;
        }
        /* Đã nhận READY thì phải gửi đủ nội dung hoặc đóng kết nối. */
        if (bytes_read <= 0)
        {
            if (bytes_read == 0)
            {
                errno = EIO;
            }
            goto network_error;
        }
        if (send_all(socket_fd, buffer, (size_t) bytes_read) < 0)
        {
            goto network_error;
        }
        remaining -= (uint64_t) bytes_read;
    }
    if (recv_status(socket_fd, CMD_PUT, &status) < 0)
    {
        goto network_error;
    }
    if (status == ST_ERROR)
    {
        errno = EIO;
        goto file_error;
    }
    if (status != ST_OK)
    {
        errno = EPROTO;
        goto network_error;
    }
    if (fstat(fd, &after_info) < 0)
    {
        goto file_error;
    }
    if (!unchanged(&before_info, &after_info))
    {
        fprintf(stderr,
            "SOURCE CHANGED %s: server accepted earlier content; run again after source is stable\n",
            relative_path);
        ++stats->failed;
        close(fd);
        return 0;
    }
    printf("PUT OK %s (%llu bytes)\n", relative_path, (unsigned long long) request.size);
    ++stats->sent;
    close(fd);
    return 0;
/* Các nhãn bên dưới gom việc dọn fd, tránh đóng thiếu khi có lỗi. */
file_error:
    {
        int saved_error = errno;
        close(fd);
        errno = saved_error;
    }
local_error:
    fprintf(stderr, "FILE ERROR %s: %s\n", relative_path, strerror(errno));
    ++stats->failed;
    return 0;
network_error:
    close(fd);
    return -1;
}

/* Duyệt thư mục con trước khi chuyển sang mục kế tiếp. */
static int scan(int socket_fd, int directory_fd, const char *prefix, unsigned depth, struct sync_stats *stats)
{
    if (depth > 64)
    {
        fprintf(stderr, "Too many directory levels: %s\n", prefix);
        ++stats->failed;
        return 0;
    }
    /* Mỗi lượt mở lại cây nguồn để quét từ đầu, không giữ vị trí lượt cũ. */
    int scan_fd = openat(directory_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan_fd < 0)
    {
        perror("open scan directory");
        ++stats->failed;
        return 0;
    }
    DIR * stream = fdopendir(scan_fd);
    if (!stream)
    {
        close(scan_fd);
        ++stats->failed;
        return 0;
    }
    int result = 0;
    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(stream);
        if (!entry)
        {
            if (errno)
            {
                perror("readdir");
                ++stats->failed;
            }
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
        {
            continue;
        }
        if (!strcmp(entry->d_name, ".sync_tmp"))
        {
            ++stats->skipped;
            continue;
        }
        char relative_path[SYNC_PATH_MAX + 1];
        int length;
        if (prefix[0] == '\0')
        {
            length = snprintf(relative_path, sizeof relative_path,
                              "%s", entry->d_name);
        }
        else
        {
            length = snprintf(relative_path, sizeof relative_path,
                              "%s/%s", prefix, entry->d_name);
        }

        if (length < 0 || (size_t) length >= sizeof relative_path || !valid_path(relative_path))
        {
            fprintf(stderr, "Invalid/long source path\n");
            ++stats->failed;
            continue;
        }
        struct stat entry_info;
        if (fstatat(directory_fd, entry->d_name, &entry_info, AT_SYMLINK_NOFOLLOW) < 0)
        {
            fprintf(stderr, "STAT ERROR %s: %s\n", relative_path, strerror(errno));
            ++stats->failed;
            continue;
        }
        if (S_ISDIR(entry_info.st_mode))
        {
            struct request request =
            {
                0
            };
            uint32_t status;
            strcpy(request.path, relative_path);
            if (send_request(socket_fd, CMD_MKDIR, &request) < 0 || recv_status(socket_fd, CMD_MKDIR,
                &status) < 0)
            {
                result = -1;
                break;
            }
            if (status == ST_ERROR)
            {
                fprintf(stderr, "MKDIR ERROR %s\n", relative_path);
                ++stats->failed;
                continue;
            }
            if (status != ST_OK)
            {
                errno = EPROTO;
                result = -1;
                break;
            }
            ++stats->directories;
            int child_fd = openat(directory_fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child_fd < 0)
            {
                perror(relative_path);
                ++stats->failed;
                continue;
            }
            result = scan(socket_fd, child_fd, relative_path, depth + 1, stats);
            close(child_fd);
            if (result < 0)
            {
                break;
            }
        }
        else if (S_ISREG(entry_info.st_mode))
        {
            if (sync_file(socket_fd, directory_fd, entry->d_name, relative_path, stats) < 0)
            {
                result = -1;
                break;
            }
        }
        else
        {
            printf("SKIP special/symlink %s\n", relative_path);
            ++stats->skipped;
        }
    }
    closedir(stream);
    return result;
}

/* Gửi nội dung thư mục nguồn vào đường dẫn đích đã chọn. */
static int sync_once(int socket_fd, int root_fd, const char *prefix, struct sync_stats *stats)
{
    memset(stats, 0, sizeof * stats);
    return scan(socket_fd, root_fd, prefix, 0, stats);
}

/* Trả -1 khi mất đồng bộ giao thức, 0 nếu còn dùng được kết nối. */
static int upload_directory(int fd, const char *local, const char *remote)
{
    int source = open(local, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (source < 0)
    {
        perror(local);
        return 0;
    }

    struct request request = {0};
    strcpy(request.path, remote);
    uint32_t status;
    int result = -1;
    if (send_request(fd, CMD_MKDIR, &request) == 0 &&
        recv_status(fd, CMD_MKDIR, &status) == 0)
    {
        if (status == ST_OK)
        {
            struct sync_stats stats;
            result = sync_once(fd, source, remote, &stats);
            if (result == 0)
            {
                printf("rsync: sent=%u same=%u failed=%u\n", stats.sent, stats.same, stats.failed);
            }
        }
        else
        {
            fprintf(stderr, "Khong tao duoc thu muc dich tren server.\n");
            result = 0;
        }
    }
    close(source);
    return result;
}

static int list_remote(int fd)
{
    if (send_request(fd, CMD_LS, NULL) < 0)
    {
        return -1;
    }
    puts("Thu muc goc tren server:");
    for (;;)
    {
        struct header item;
        char name[SYNC_PATH_MAX + 1];
        if (recv_header(fd, &item) != 1 || item.type != (RESPONSE_FLAG | CMD_LS))
        {
            return -1;
        }
        if (item.length == 0 && (item.status == ST_OK || item.status == ST_ERROR))
        {
            if (item.status == ST_ERROR)
            {
                fprintf(stderr, "Khong doc duoc danh sach tren server.\n");
            }
            return 0;
        }
        if (item.status != ST_READY || item.length == 0 || item.length > SYNC_PATH_MAX ||
            recv_exact(fd, name, item.length) != 1)
        {
            return -1;
        }
        name[item.length] = '\0';
        puts(name);
    }
}

/* ---------- Lệnh clone: tải thư mục từ server về máy này ---------- */

/* Ghi đủ dữ liệu vào tệp, xử lý trường hợp ghi thiếu. */
static int write_all_file(int fd, const void *data, size_t length)
{
    const unsigned char *p = data;
    while (length)
    {
        ssize_t bytes_written = write(fd, p, length);
        if (bytes_written < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (bytes_written == 0)
        {
            errno = EIO;
            return -1;
        }
        p += bytes_written;
        length -= (size_t) bytes_written;
    }
    return 0;
}

/* Chỉ cho phép thay đích chưa có hoặc đích là tệp thường. */
static int replaceable(int parent_fd, const char *filename)
{
    struct stat st;
    if (fstatat(parent_fd, filename, &st, AT_SYMLINK_NOFOLLOW) == 0)
    {
        return S_ISREG(st.st_mode);
    }
    return errno == ENOENT;
}

/* Mở lần lượt các thư mục cha, không đi theo liên kết mềm, giống phía server.
 * Hàm gọi phải đóng fd được trả về. */
static int parent_directory(int root, const char *path, int create, char filename[SYNC_PATH_MAX + 1])
{
    char copy[SYNC_PATH_MAX + 1];
    strcpy(copy, path);
    char *last_slash = strrchr(copy, '/');
    int current_fd = dup(root);
    if (current_fd < 0)
    {
        return -1;
    }
    if (!last_slash)
    {
        strcpy(filename, copy);
        return current_fd;
    }
    *last_slash = 0;
    strcpy(filename, last_slash + 1);
    char *save_position = NULL;
    for (char *part = strtok_r(copy, "/", &save_position); part; part = strtok_r(NULL, "/", &save_position))
    {
        if (create && mkdirat(current_fd, part, 0755) < 0 && errno != EEXIST)
        {
            close(current_fd);
            return -1;
        }
        int next_fd = openat(current_fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next_fd < 0)
        {
            close(current_fd);
            return -1;
        }
        close(current_fd);
        current_fd = next_fd;
    }
    return current_fd;
}

static void free_tree(struct tree_list *list)
{
    for (size_t i = 0; i < list->count; ++i)
    {
        free(list->items[i].path);
    }
    free(list->items);
    *list = (struct tree_list) {0};
}

static int append_tree(struct tree_list *list, char kind, char *path)
{
    if (list->count == list->capacity)
    {
        size_t capacity = list->capacity ? list->capacity * 2 : 64;
        struct tree_entry *items = realloc(list->items, capacity * sizeof *items);
        if (!items)
        {
            return -1;
        }
        list->items = items;
        list->capacity = capacity;
    }
    list->items[list->count].kind = kind;
    list->items[list->count].path = path;
    ++list->count;
    return 0;
}

/* Gửi TREE rồi nhận hết danh sách. Client phải nhận đủ danh sách trước khi gửi GET
 * vì các gói TREE vẫn đang chiếm kết nối. Trả -1 khi mất đồng bộ giao thức. */
static int recv_tree(int fd, const char *remote, struct tree_list *list, uint32_t *final_status)
{
    struct request request = {0};
    strcpy(request.path, remote);
    if (send_request(fd, CMD_TREE, &request) < 0)
    {
        return -1;
    }
    for (;;)
    {
        struct header item;
        unsigned char data[1 + SYNC_PATH_MAX];
        if (recv_header(fd, &item) != 1 || item.type != (RESPONSE_FLAG | CMD_TREE))
        {
            return -1;
        }
        if (item.length == 0 && (item.status == ST_OK || item.status == ST_ERROR))
        {
            *final_status = item.status;
            return 0;
        }
        if (item.status != ST_READY || item.length < 2 || item.length > sizeof data ||
            list->count >= SYNC_TREE_MAX || recv_exact(fd, data, item.length) != 1)
        {
            errno = EPROTO;
            return -1;
        }
        char kind = (char) data[0];
        size_t length = item.length - 1;
        if ((kind != 'd' && kind != 'f') || memchr(data + 1, 0, length))
        {
            errno = EPROTO;
            return -1;
        }
        char *path = malloc(length + 1);
        if (!path)
        {
            return -1;
        }
        memcpy(path, data + 1, length);
        path[length] = '\0';
        /* Không tin đường dẫn từ server: chặn "..", đường dẫn tuyệt đối và .sync_tmp. */
        if (!valid_path(path) || append_tree(list, kind, path) < 0)
        {
            free(path);
            errno = EPROTO;
            return -1;
        }
    }
}

static void make_local_directory(int root_fd, const char *relative, struct clone_stats *stats)
{
    char filename[SYNC_PATH_MAX + 1];
    int ok = 0;
    int parent_fd = parent_directory(root_fd, relative, 1, filename);
    if (parent_fd >= 0)
    {
        if (mkdirat(parent_fd, filename, 0755) == 0 || errno == EEXIST)
        {
            int fd = openat(parent_fd, filename, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0)
            {
                ok = 1;
                close(fd);
            }
        }
        int saved_error = errno;
        close(parent_fd);
        errno = saved_error;
    }
    if (ok)
    {
        ++stats->directories;
    }
    else
    {
        fprintf(stderr, "MKDIR ERROR %s: %s\n", relative, strerror(errno));
        ++stats->failed;
    }
}

/* Tạo tệp tạm trong .sync_tmp của thư mục đích. Quyền 0644 còn được umask lọc như tệp thường. */
static int create_temp(int temp_dir, char name[32])
{
    static unsigned counter;
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        snprintf(name, 32, "get-%ld-%u", (long) getpid(), counter++);
        int fd = openat(temp_dir, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd >= 0 || errno != EEXIST)
        {
            return fd;
        }
    }
    errno = EEXIST;
    return -1;
}

/* Tải một tệp. Nếu đã có bản local, gửi kèm kích thước và SHA-256 để server trả SAME
 * khi giống. Tệp nhận vào tệp tạm, khớp SHA-256 mới thay tệp đích bằng renameat().
 * Trả -1 khi mất đồng bộ giao thức, 0 nếu còn dùng được kết nối. */
static int fetch_file(int socket_fd, int root_fd, int temp_dir, const char *remote, const char *relative,
    struct clone_stats *stats)
{
    struct request request = {0};
    char filename[SYNC_PATH_MAX + 1];
    int length = snprintf(request.path, sizeof request.path, "%s/%s", remote, relative);
    if (length < 0 || (size_t) length >= sizeof request.path || !valid_path(request.path))
    {
        fprintf(stderr, "Invalid/long path %s\n", relative);
        ++stats->failed;
        return 0;
    }
    int parent_fd = parent_directory(root_fd, relative, 1, filename);
    if (parent_fd < 0)
    {
        fprintf(stderr, "FILE ERROR %s: %s\n", relative, strerror(errno));
        ++stats->failed;
        return 0;
    }

    /* Chưa có bản local thì để hash toàn 0, không trùng SHA-256 của tệp nào nên server luôn gửi. */
    struct stat st;
    if (fstatat(parent_fd, filename, &st, AT_SYMLINK_NOFOLLOW) == 0)
    {
        if (!S_ISREG(st.st_mode))
        {
            fprintf(stderr, "SKIP %s: local path is not a regular file\n", relative);
            ++stats->failed;
            close(parent_fd);
            return 0;
        }
        /* Tệp local quá lớn thì server sẽ từ chối yêu cầu, nên coi như chưa có. */
        if ((uint64_t) st.st_size <= SYNC_FILE_MAX)
        {
            int local_fd = openat(parent_fd, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (local_fd < 0 || hash_fd(local_fd, request.hash) < 0)
            {
                fprintf(stderr, "FILE ERROR %s: %s\n", relative, strerror(errno));
                if (local_fd >= 0)
                {
                    close(local_fd);
                }
                ++stats->failed;
                close(parent_fd);
                return 0;
            }
            close(local_fd);
            request.size = (uint64_t) st.st_size;
        }
    }
    else if (errno != ENOENT)
    {
        fprintf(stderr, "FILE ERROR %s: %s\n", relative, strerror(errno));
        ++stats->failed;
        close(parent_fd);
        return 0;
    }

    struct header header;
    unsigned char metadata[8 + SYNC_HASH_SIZE];
    if (send_request(socket_fd, CMD_GET, &request) < 0 || recv_header(socket_fd, &header) != 1 ||
        header.type != (RESPONSE_FLAG | CMD_GET))
    {
        goto network_error;
    }
    if (header.length == 0 && header.status == ST_SAME)
    {
        printf("SAME %s\n", relative);
        ++stats->same;
        close(parent_fd);
        return 0;
    }
    if (header.length == 0 && header.status == ST_ERROR)
    {
        fprintf(stderr, "GET ERROR %s\n", relative);
        ++stats->failed;
        close(parent_fd);
        return 0;
    }
    if (header.status != ST_READY || header.length != sizeof metadata ||
        recv_exact(socket_fd, metadata, sizeof metadata) != 1)
    {
        goto network_error;
    }
    uint64_t size = get64(metadata);
    if (size > SYNC_FILE_MAX)
    {
        goto network_error;
    }

    char temp_name[32];
    int temp = create_temp(temp_dir, temp_name);
    int write_error = temp < 0 ? errno : 0;
    unsigned char buffer[SYNC_BUFFER_SIZE];
    uint64_t remaining = size;
    while (remaining)
    {
        size_t want = sizeof buffer;
        if (remaining < sizeof buffer)
        {
            want = (size_t) remaining;
        }
        if (recv_exact(socket_fd, buffer, want) != 1)
        {
            if (temp >= 0)
            {
                close(temp);
                unlinkat(temp_dir, temp_name, 0);
            }
            goto network_error;
        }
        /* Lỗi ghi đĩa vẫn phải đọc hết phần còn lại để giữ đúng giao thức. */
        if (!write_error && write_all_file(temp, buffer, want) < 0)
        {
            write_error = errno;
        }
        remaining -= want;
    }

    int committed = 0;
    unsigned char digest[SYNC_HASH_SIZE];
    if (write_error)
    {
        fprintf(stderr, "FILE ERROR %s: %s\n", relative, strerror(write_error));
    }
    else if (hash_fd(temp, digest) < 0)
    {
        fprintf(stderr, "FILE ERROR %s: %s\n", relative, strerror(errno));
    }
    else if (memcmp(digest, metadata + 8, SYNC_HASH_SIZE) != 0)
    {
        fprintf(stderr, "GET ERROR %s: SHA-256 mismatch\n", relative);
    }
    else if (!replaceable(parent_fd, filename))
    {
        fprintf(stderr, "SKIP %s: local path is not a regular file\n", relative);
    }
    else if (renameat(temp_dir, temp_name, parent_fd, filename) < 0)
    {
        fprintf(stderr, "FILE ERROR %s: %s\n", relative, strerror(errno));
    }
    else
    {
        committed = 1;
    }
    if (temp >= 0)
    {
        close(temp);
        if (!committed)
        {
            unlinkat(temp_dir, temp_name, 0);
        }
    }
    close(parent_fd);
    if (committed)
    {
        printf("GET OK %s (%llu bytes)\n", relative, (unsigned long long) size);
        ++stats->received;
    }
    else
    {
        ++stats->failed;
    }
    return 0;
network_error:
    close(parent_fd);
    return -1;
}

/* Tải thư mục remote trên server về thư mục local. Tệp chỉ có ở local được giữ nguyên.
 * Trả -1 khi mất đồng bộ giao thức, 0 nếu còn dùng được kết nối. */
static int clone_directory(int fd, const char *remote, const char *local)
{
    struct tree_list list = {0};
    uint32_t status;
    if (recv_tree(fd, remote, &list, &status) < 0)
    {
        free_tree(&list);
        return -1;
    }
    if (status == ST_ERROR && list.count == 0)
    {
        fprintf(stderr, "Khong doc duoc thu muc %s tren server.\n", remote);
        free_tree(&list);
        return 0;
    }
    if (status == ST_ERROR)
    {
        fprintf(stderr, "Canh bao: server chi doc duoc mot phan thu muc %s.\n", remote);
    }

    if (mkdir(local, 0755) < 0 && errno != EEXIST)
    {
        perror(local);
        free_tree(&list);
        return 0;
    }
    int root_fd = open(local, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0)
    {
        perror(local);
        free_tree(&list);
        return 0;
    }
    /* Tệp tạm nằm trong cùng thư mục đích để renameat() không phải chép qua hệ thống tệp khác. */
    if (mkdirat(root_fd, ".sync_tmp", 0700) < 0 && errno != EEXIST)
    {
        perror(".sync_tmp");
        close(root_fd);
        free_tree(&list);
        return 0;
    }
    int temp_dir = openat(root_fd, ".sync_tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (temp_dir < 0)
    {
        perror(".sync_tmp");
        close(root_fd);
        free_tree(&list);
        return 0;
    }

    struct clone_stats stats = {0};
    int result = 0;
    for (size_t i = 0; i < list.count && result == 0; ++i)
    {
        const struct tree_entry *entry = &list.items[i];
        if (entry->kind == 'd')
        {
            make_local_directory(root_fd, entry->path, &stats);
        }
        else
        {
            result = fetch_file(fd, root_fd, temp_dir, remote, entry->path, &stats);
        }
    }
    close(temp_dir);
    /* Xóa .sync_tmp nếu đã rỗng; còn tệp sót lại thì giữ để không mất dữ liệu. */
    unlinkat(root_fd, ".sync_tmp", AT_REMOVEDIR);
    close(root_fd);
    free_tree(&list);
    if (result == 0)
    {
        printf("clone: received=%u same=%u failed=%u\n", stats.received, stats.same, stats.failed);
    }
    return result;
}

static void help(void)
{
    puts("ls                         Xem muc trong thu muc goc cua server");
    puts("rsync <nguon-local> <dich-server>");
    puts("clone <nguon-server> <dich-local>");
    puts("help                       Xem huong dan");
    puts("quit                       Dong ket noi");
}

static int run_commands(int fd)
{
    char *line = NULL;
    size_t capacity = 0;
    int result = 0;
    help();
    for (;;)
    {
        fputs("sync> ", stdout);
        fflush(stdout);
        if (getline(&line, &capacity, stdin) < 0)
        {
            break;
        }

        const char *separators = " \t\r\n";
        char *command = strtok(line, separators);
        if (!command)
        {
            continue;
        }
        char *first = strtok(NULL, separators);
        char *second = strtok(NULL, separators);
        char *extra = strtok(NULL, separators);

        if (!first && strcmp(command, "quit") == 0)
        {
            break;
        }
        if (!first && strcmp(command, "help") == 0)
        {
            help();
        }
        else if (!first && strcmp(command, "ls") == 0)
        {
            result = list_remote(fd);
        }
        else if (second && !extra && strcmp(command, "rsync") == 0 && valid_path(second))
        {
            result = upload_directory(fd, first, second);
        }
        else if (second && !extra && strcmp(command, "clone") == 0 && valid_path(first))
        {
            result = clone_directory(fd, first, second);
        }
        else
        {
            fprintf(stderr, "Lenh hoac duong dan khong hop le. Go help.\n");
        }
        if (result < 0)
        {
            break;
        }
    }
    free(line);
    if (result == 0)
    {
        uint32_t status;
        if (send_request(fd, CMD_QUIT, NULL) < 0 ||
            recv_status(fd, CMD_QUIT, &status) < 0 || status != ST_OK)
        {
            result = -1;
        }
    }
    return result;
}

/* Bật TCP keepalive: nếu server mất mạng hoặc tắt đột ngột, kết nối bị đóng sau khoảng 2 phút
 * thay vì client chờ mãi. */
static void enable_keepalive(int fd)
{
    int yes = 1, idle = 60, interval = 10, count = 6;
    (void) setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof yes);
    (void) setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    (void) setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof interval);
    (void) setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof count);
}

/* Phân giải tên máy (IPv4, tên miền hoặc tên trong mạng Tailscale) rồi thử lần lượt từng địa chỉ.
 * Server chỉ nghe IPv4 nên chỉ lấy địa chỉ IPv4. Mỗi lần thử chờ tối đa SYNC_CONNECT_TIMEOUT giây. */
static int connect_server(const char *host, const char *port)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *addresses;
    int return_code = getaddrinfo(host, port, &hints, &addresses);
    if (return_code != 0)
    {
        fprintf(stderr, "Khong tim thay may chu %s: %s\n", host, gai_strerror(return_code));
        return -1;
    }
    int fd = -1;
    int saved_error = 0;
    for (struct addrinfo *address = addresses; address; address = address->ai_next)
    {
        fd = socket(address->ai_family, address->ai_socktype | SOCK_CLOEXEC, address->ai_protocol);
        if (fd < 0)
        {
            saved_error = errno;
            continue;
        }
        /* Trên Linux, SO_SNDTIMEO cũng giới hạn thời gian connect(). Kết nối xong thì bỏ giới hạn. */
        struct timeval timeout = {SYNC_CONNECT_TIMEOUT, 0}, no_timeout = {0, 0};
        (void) setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        if (connect(fd, address->ai_addr, address->ai_addrlen) == 0)
        {
            (void) setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &no_timeout, sizeof no_timeout);
            break;
        }
        saved_error = errno == EINPROGRESS ? ETIMEDOUT : errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addresses);
    if (fd < 0)
    {
        fprintf(stderr, "Khong ket noi duoc %s:%s: %s\n", host, port, strerror(saved_error));
    }
    return fd;
}

/* Gói đầu tiên của mỗi phiên: gửi mã bí mật trong biến SYNC_TOKEN (rỗng nếu chưa đặt).
 * Server không đặt mã thì nhận mọi kết nối; có đặt thì mã phải khớp. */
static int authenticate(int fd)
{
    const char *token = getenv("SYNC_TOKEN");
    if (!token)
    {
        token = "";
    }
    size_t length = strlen(token);
    if (length > SYNC_TOKEN_MAX)
    {
        fprintf(stderr, "SYNC_TOKEN qua dai (toi da %d ky tu).\n", SYNC_TOKEN_MAX);
        return -1;
    }
    unsigned char data[4 + SYNC_TOKEN_MAX];
    put32(data, (uint32_t) length);
    memcpy(data + 4, token, length);
    struct header header =
    {
        CMD_AUTH, 0, (uint32_t) (4 + length)
    };
    uint32_t status;
    if (send_header(fd, &header) < 0 || send_all(fd, data, 4 + length) < 0 ||
        recv_status(fd, CMD_AUTH, &status) < 0)
    {
        fprintf(stderr, "Server dong ket noi khi xac thuc.\n");
        return -1;
    }
    if (status != ST_OK)
    {
        fprintf(stderr, "Server tu choi ket noi: SYNC_TOKEN sai hoac chua dat.\n");
        return -1;
    }
    return 0;
}

static void usage(const char *program)
{
    fprintf(stderr, "Usage: %s [host [port]]\n", program);
    fprintf(stderr, "  host: IPv4 hoac ten may. Mac dinh lay tu SYNC_SERVER, khong co thi 127.0.0.1.\n");
    fprintf(stderr, "  port: mac dinh lay tu SYNC_PORT, khong co thi 9000.\n");
    fprintf(stderr, "  Ma bi mat (neu server yeu cau) dat trong bien SYNC_TOKEN.\n");
}

int main(int argc, char **argv)
{
    /* Thứ tự ưu tiên: tham số dòng lệnh, rồi biến môi trường, rồi 127.0.0.1:9000.
     * Đặt SYNC_SERVER một lần để client luôn nối tới server tĩnh của nhóm. */
    const char *host = getenv("SYNC_SERVER");
    const char *port_text = getenv("SYNC_PORT");
    if (!host || !*host)
    {
        host = "127.0.0.1";
    }
    if (!port_text || !*port_text)
    {
        port_text = "9000";
    }
    if (argc >= 2 && !strcmp(argv[1], "--help"))
    {
        usage(argv[0]);
        return 0;
    }
    if (argc > 3)
    {
        usage(argv[0]);
        return 1;
    }
    if (argc >= 2)
    {
        host = argv[1];
    }
    if (argc == 3)
    {
        port_text = argv[2];
    }
    uint16_t port;
    if (parse_port(port_text, &port) < 0)
    {
        fprintf(stderr, "Cong khong hop le: %s\n", port_text);
        usage(argv[0]);
        return 1;
    }
    char port_string[6];
    snprintf(port_string, sizeof port_string, "%u", (unsigned) port);

    int fd = connect_server(host, port_string);
    if (fd < 0)
    {
        return 1;
    }
    enable_keepalive(fd);
    if (authenticate(fd) < 0)
    {
        close(fd);
        return 1;
    }
    int result = run_commands(fd);
    close(fd);
    if (result < 0)
    {
        fprintf(stderr, "Ket noi bi ngat hoac phan hoi khong hop le.\n");
        return 1;
    }
    return 0;
}
