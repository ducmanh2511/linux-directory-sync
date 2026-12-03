# Đồng bộ thư mục giữa hai máy Linux

Bài tập lớn môn Hệ điều hành. Chương trình viết bằng C, dùng TCP socket để đồng bộ thư mục theo lệnh: đẩy từ client lên server bằng `rsync` và tải từ server về client bằng `clone`. Mỗi kết nối được server giao cho một luồng riêng.

## Mã nguồn

| Tệp | Vai trò |
|---|---|
| `client.c` | Đọc lệnh, duyệt thư mục nguồn, tính SHA-256 và gửi tệp cần cập nhật. Khi `clone`, nhận danh sách từ server và tải về các tệp khác bản local. |
| `server.c` | Nhận kết nối, tạo luồng, kiểm tra tệp đích và lưu dữ liệu. Khi `clone`, liệt kê cây thư mục và gửi tệp. |
| `Makefile` | Build hai chương trình `server` và `client`. |

## Build và chạy

Trên Ubuntu hoặc WSL Ubuntu, cài các gói sau nếu còn thiếu.

```bash
sudo apt install build-essential libssl-dev
```

Mở terminal trong thư mục chứa `Makefile`. Ví dụ, nếu dự án nằm ở `~/OS_Project`, chạy `cd ~/OS_Project` trước.

**Terminal 1** build rồi bật server. Server dùng cổng TCP 9000 và tạo thư mục `storage2/` tại nơi bạn chạy chương trình.

```bash
make
./server
```

**Terminal 2** đứng cùng thư mục dự án rồi chạy `./client`. Mặc định client kết nối đến `127.0.0.1:9000`. Có thể chỉ định máy khác bằng `./client <máy> [cổng]`, trong đó `<máy>` là địa chỉ IPv4 hoặc tên máy. Tại dấu nhắc `sync>`, dùng các lệnh sau.

| Lệnh | Tác dụng |
|---|---|
| `ls` | Liệt kê các mục ngay dưới thư mục lưu trữ của server. |
| `rsync <nguồn> <đích>` | Đẩy tệp mới hoặc đã sửa và bỏ qua tệp có nội dung giống. |
| `clone <nguồn> <đích>` | Tải một thư mục trên server về máy client và bỏ qua tệp có nội dung giống. |
| `quit` | Đóng phiên client. |

`rsync` và `clone` ở đây là lệnh bên trong chương trình. Với `rsync`, nguồn được tính từ thư mục nơi bạn chạy client, còn đích được tính từ `storage2/` trên server. `clone` thì ngược lại: nguồn tính từ `storage2/`, đích tính từ nơi chạy client. Khi nhập lệnh, dùng đường dẫn không có dấu cách. Đường dẫn phía server dùng chữ ASCII, số, `_`, `-`, `.` hoặc `/`, ví dụ `nhom/baitap`.

## Demo đồng bộ

Nếu thư mục nguồn của bạn là `~/mau` và client chạy từ `~/OS_Project`, nhập từng dòng tại `sync>`.

```text
rsync ../mau baitap
ls
rsync ../mau baitap
```

Nếu dùng thư mục mẫu `mau/` nằm ngay trong dự án, thay `../mau` bằng `mau`.

- Lần đầu với đích mới, client in `PUT OK` cho mỗi tệp gửi thành công.
- Lần chạy lại, tệp có nội dung giống hiện `SAME`.
- Thử sửa một tệp hoặc thêm tệp vào nguồn rồi chạy lại cùng lệnh. Tệp mới hoặc đã sửa hiện `PUT OK`, tệp giữ nguyên hiện `SAME`.

Nếu nguồn có `docs/hello.txt`, kiểm tra bản nhận từ một terminal Bash đứng trong dự án.

```bash
cmp ~/mau/docs/hello.txt storage2/baitap/docs/hello.txt && echo "Hai tep giong nhau"
```

Đổi tên đích khi muốn lặp lại ca gửi lần đầu.

## Demo tải về bằng clone

Sau khi đã `rsync ../mau baitap`, nhập tại `sync>`.

```text
clone baitap ban_sao
clone baitap ban_sao
```

- Lần đầu, client tạo thư mục `ban_sao/` nếu chưa có, tạo các thư mục con và in `GET OK` cho mỗi tệp tải thành công.
- Lần chạy lại, tệp có nội dung giống hiện `SAME`.
- Thử sửa hoặc xóa một tệp trong `ban_sao/` rồi chạy lại. Chỉ tệp đó được tải lại. Tệp chỉ có trong `ban_sao/` được giữ nguyên.
- Có thể tải một thư mục con, ví dụ `clone baitap/docs tai_lieu`.

Kiểm tra bản tải về từ Bash.

```bash
diff -r ~/mau ban_sao && echo "Giong het ban tren server"
```

Cách hoạt động: client gửi `TREE` để nhận danh sách thư mục và tệp bên dưới nguồn. Với mỗi tệp, client gửi `GET` kèm kích thước và SHA-256 của bản local nếu có. Server trả `SAME` nếu giống. Nếu khác, server báo kích thước và SHA-256 rồi gửi nội dung. Client nhận vào tệp tạm trong `ban_sao/.sync_tmp/`, kiểm tra SHA-256 rồi thay tệp đích bằng `renameat()`. Server chỉ giữ mutex lúc mở tệp. Vì `rsync` luôn thay tệp bằng `renameat()` chứ không ghi đè tại chỗ, nếu phiên khác cập nhật đúng tệp đang được gửi, client vẫn nhận trọn bản cũ hoặc trọn bản mới. Liên kết mềm và tệp đặc biệt trên server không được tải về.

## Demo xử lý đồng thời

**Hai phiên cùng mở.** Giữ client A ở `sync>`. Mở terminal khác trong dự án, chạy `./client` rồi nhập `rsync ../mau baitap2` trong client B. B có thể nhận `PUT OK` khi A vẫn kết nối. Xem hai mã phiên khác nhau trong log `CONNECTED` của server. Ca này kiểm tra server phục vụ nhiều phiên đang mở.

**Cùng cập nhật một tệp đích.** Chuẩn bị hai nguồn trong Bash.

```bash
mkdir -p demo_a/docs demo_b/docs
printf 'BAN A\n' > demo_a/docs/hello.txt
printf 'BAN B\n' > demo_b/docs/hello.txt
```

Trong client A, nhập `rsync demo_a cung_dich`. Trong client B, nhập `rsync demo_b cung_dich`. Nếu cả hai lần cập nhật thành công, đối chiếu thứ tự các dòng `COMMIT cung_dich/docs/hello.txt` trong log server với nội dung tệp cuối.

```bash
cat storage2/cung_dich/docs/hello.txt
```

Server nhận mỗi bản vào tệp tạm riêng. Sau khi nhận đủ và kiểm tra SHA-256, luồng lấy mutex để kiểm tra và thay tệp đích bằng `renameat()`. Bản được thay sau cùng là bản cuối. Quy tắc này áp dụng theo từng tệp. Kết quả cuối chỉ cho biết bản nào được giữ. Để xác nhận hai lượt truyền chồng thời gian, cần quan sát một lượt hoàn thành trong khi lượt kia đang truyền dở.

## Chạy giữa hai máy Linux

Build trên cả hai máy. Máy A chạy `./server` và dùng `hostname -I` để xem địa chỉ IPv4 LAN. Máy B chạy `./client 192.168.1.10`, thay địa chỉ ví dụ bằng IPv4 LAN của A. TCP cổng 9000 cần truy cập được từ máy B. Nhập lệnh đồng bộ ở B và kiểm tra `storage2/` ở A.

## Chạy trên server tĩnh

Server tĩnh là một máy Linux luôn bật, có địa chỉ cố định. Cả nhóm nối vào đó thay vì chạy server trên máy của mình. Máy đó có thể là máy ảo trên cloud có IP công khai, hoặc một máy trong nhóm dùng Tailscale để có địa chỉ cố định dạng `100.x.y.z`.

### Mã bí mật

Server không đặt mã thì ai kết nối được đến cổng 9000 cũng đọc và ghi được. Khi server mở ra Internet, đặt cùng một mã ở server và mọi client qua biến môi trường `SYNC_TOKEN`. Tạo một mã ngẫu nhiên bằng lệnh sau.

```bash
openssl rand -hex 16
```

Mỗi phiên, client gửi mã trong gói đầu tiên (lệnh `AUTH`). Mã sai thì server chờ 1 giây, trả lỗi rồi đóng kết nối, và client in `Server tu choi ket noi`. Kết nối không gửi mã trong 10 giây cũng bị đóng. Dữ liệu và mã đi trên mạng không được mã hóa. Nếu cần mã hóa, nối qua Tailscale hoặc qua đường hầm SSH.

### Cài server thành dịch vụ nền

Trên máy chủ Ubuntu, đứng trong thư mục dự án và chạy.

```bash
sudo apt install build-essential libssl-dev
make
sudo bash deploy/install-server.sh
```

Script chép `server` vào `/opt/linux-sync/`, tạo mã bí mật ngẫu nhiên trong `/etc/linux-sync.env` nếu chưa có, rồi bật dịch vụ `deploy/linux-sync.service`. Dịch vụ chạy server bằng một tài khoản tạm không có quyền gì và lưu dữ liệu ở `/var/lib/linux-sync/storage`. Server tự chạy lại khi bị lỗi hoặc khi máy khởi động lại. Sau khi sửa code, chạy lại `make` và script để cập nhật. Mã cũ được giữ nguyên.

Xem log bằng `journalctl -u linux-sync -f`, trong đó dòng `CONNECTED from <IP>` cho biết máy nào vừa nối vào. Lấy mã để gửi cho cả nhóm bằng `sudo cat /etc/linux-sync.env`.

Nếu là máy ảo trên cloud, mở cổng TCP 9000 ở tường lửa của nhà cung cấp, ví dụ Network Security Group trên Azure. Nếu máy có bật `ufw`, chạy thêm `sudo ufw allow 9000/tcp`. Với Tailscale thì không cần mở cổng ra Internet.

### Dùng Tailscale

Nhóm dùng Tailscale để có server tĩnh mà không phải thuê máy. Tailscale nối các máy của nhóm thành một mạng riêng. Mỗi máy có một địa chỉ cố định dạng `100.x.y.z` và một tên máy, dùng được từ bất kỳ đâu có Internet. Đường truyền được mã hóa, và dùng miễn phí.

**Trên máy làm server** (Ubuntu hoặc WSL Ubuntu đã bật systemd), cài Tailscale vào chính môi trường Linux chạy server.

```bash
curl -fsSL https://tailscale.com/install.sh | sh
sudo tailscale up --hostname=linux-sync-server
tailscale ip -4
```

Lệnh `tailscale up` in ra một đường link. Mở link đó để đăng nhập tài khoản Tailscale của người làm server. `tailscale ip -4` in địa chỉ cố định của server. Sau đó cài server theo mục trên.

Người làm server chia sẻ riêng máy server cho các thành viên, không mời họ vào cả mạng. Khi được mời vào mạng, theo cấu hình mặc định thành viên vào được mọi máy trong đó. Khi chỉ được chia sẻ một máy, họ chỉ thấy máy server, và máy server cũng không tự kết nối ngược sang máy của họ được. Cách chia sẻ:

1. Vào trang Machines của Tailscale admin console, mở menu `...` ở dòng `linux-sync-server`, chọn Share.
2. Chọn Copy invite link, bật Reusable link, bấm Copy share link rồi gửi link vào nhóm. Cũng có thể chọn Share by email để gửi tới email từng người.
3. Link chưa dùng hết hạn sau 30 ngày. Khi cả nhóm đã nhận, có thể thu hồi link ở cùng hộp thoại Share bằng Revoke invite. Người đã nhận vẫn dùng được.

Nếu server chạy trong WSL, giữ một cửa sổ WSL mở trong lúc nhóm dùng, ví dụ cửa sổ đang chạy `journalctl -u linux-sync -f`, vì Windows tự tắt WSL khoảng 15 giây sau khi không còn cửa sổ nào. Mở lại WSL thì Tailscale và server tự chạy lại. Máy Windows cũng không được ngủ.

**Trên máy mỗi thành viên**, mở link chia sẻ, đăng nhập hoặc tạo tài khoản Tailscale miễn phí rồi chấp nhận. Cài Tailscale vào môi trường Linux chạy client (`curl -fsSL https://tailscale.com/install.sh | sh` rồi `sudo tailscale up`), đăng nhập bằng đúng tài khoản vừa chấp nhận, rồi đặt trong `~/.bashrc`.

```bash
export SYNC_SERVER=100.x.y.z
export SYNC_TOKEN=ma_bi_mat_cua_nhom
```

Thay `100.x.y.z` bằng địa chỉ in ra từ `tailscale ip -4` trên máy server. Với máy được chia sẻ, tên ngắn `linux-sync-server` không dùng được, chỉ dùng được tên đầy đủ dạng `linux-sync-server.<tên-mạng>.ts.net` hoặc địa chỉ IP. Kiểm tra mạng bằng `tailscale ping 100.x.y.z`.

### Cấu hình client

Mỗi thành viên đặt một lần trong `~/.bashrc`, thay địa chỉ và mã bằng giá trị thật.

```bash
export SYNC_SERVER=20.1.2.3
export SYNC_TOKEN=ma_bi_mat_cua_nhom
```

`SYNC_SERVER` nhận IPv4 hoặc tên máy, ví dụ tên máy trong Tailscale. Có thể đổi cổng bằng `SYNC_PORT`. Sau đó chỉ cần chạy `./client` là nối tới server tĩnh. Tham số dòng lệnh vẫn được ưu tiên, nên `./client 127.0.0.1` vẫn dùng được để thử với server local. Nếu không nối được trong 10 giây, client báo lỗi và thoát. Khi một bên mất mạng hoặc tắt máy đột ngột, TCP keepalive đóng kết nối sau khoảng 2 phút.

### Chuyển server sang máy khác

Server chạy trên máy nào cũng được, miễn là Ubuntu hoặc WSL Ubuntu có bật systemd. Nên chọn máy hay bật nhất. Máy chạy Linux thật tốt hơn WSL vì không cần giữ cửa sổ nào mở.

1. **Sao lưu dữ liệu.** Từ một client đang nối được server cũ, `clone` từng thư mục cần giữ về máy, ví dụ `clone nhom/bai_tap sao_luu/bai_tap`.
2. **Giữ mã cũ, nếu muốn.** Chép nội dung `/etc/linux-sync.env` trên máy cũ sang đúng đường dẫn đó trên máy mới trước khi cài. Script cài giữ nguyên tệp đã có, nên cả nhóm không phải đổi `SYNC_TOKEN`.
3. **Gỡ server trên máy cũ.**

   ```bash
   sudo systemctl stop linux-sync
   sudo systemctl clean --what=state linux-sync
   sudo systemctl disable linux-sync
   sudo rm -r /opt/linux-sync /etc/systemd/system/linux-sync.service /etc/linux-sync.env
   sudo systemctl daemon-reload
   sudo tailscale logout
   ```

   `systemctl clean --what=state` xóa thư mục dữ liệu `/var/lib/linux-sync`. Sau `tailscale logout`, vào trang Machines của admin console, mở menu `...` ở dòng `linux-sync-server` và chọn Remove. Nếu không xóa máy cũ, máy mới vào cùng mạng sẽ bị đặt tên `linux-sync-server-1`.
4. **Cài server trên máy mới** theo mục "Dùng Tailscale" và "Cài server thành dịch vụ nền", rồi `rsync` các thư mục đã sao lưu lên lại.
5. **Báo cho nhóm.** Link chia sẻ gắn với từng máy, nên phải tạo link chia sẻ mới cho máy mới và mọi người chấp nhận lại. Địa chỉ cũng đổi theo máy, nên mỗi người sửa `SYNC_SERVER` trong `~/.bashrc` sang địa chỉ mà `tailscale ip -4` in ra trên máy mới. Nếu không giữ mã cũ thì gửi thêm mã mới.

## Phạm vi

Bản này đồng bộ theo lệnh, theo hai chiều tách riêng: `rsync` đẩy lên và `clone` tải về. Cả hai chỉ thêm và cập nhật tệp. Tệp bị xóa ở nguồn vẫn còn ở đích.
