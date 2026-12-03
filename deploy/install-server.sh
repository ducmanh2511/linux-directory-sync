#!/bin/bash
# Cài server thành dịch vụ systemd trên máy chủ Linux, kể cả WSL Ubuntu đã bật systemd.
# Build trước bằng tài khoản thường rồi mới chạy script bằng sudo, đứng ở thư mục dự án:
#   make
#   sudo bash deploy/install-server.sh
# Chạy lại sau mỗi lần build để cập nhật server. Mã bí mật đã có được giữ nguyên.
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "Hay chay bang sudo: sudo bash deploy/install-server.sh" >&2
    exit 1
fi
cd "$(dirname "$0")/.."
if [ ! -x server ]; then
    echo "Chua co tep server. Chay 'make' (khong dung sudo) truoc." >&2
    exit 1
fi
if [ "$(ps -p 1 -o comm=)" != systemd ]; then
    echo "May nay chua chay systemd. Voi WSL, them '[boot]' va 'systemd=true' vao /etc/wsl.conf roi chay 'wsl --shutdown' tren Windows." >&2
    exit 1
fi

install -D -m 755 server /opt/linux-sync/server
if [ ! -s /etc/linux-sync.env ]; then
    (umask 077 && echo "SYNC_TOKEN=$(openssl rand -hex 16)" > /etc/linux-sync.env)
    echo "Da tao ma bi mat moi trong /etc/linux-sync.env"
fi
install -m 644 deploy/linux-sync.service /etc/systemd/system/linux-sync.service
systemctl daemon-reload
systemctl enable linux-sync > /dev/null 2>&1
systemctl restart linux-sync
sleep 1
if ! systemctl is-active --quiet linux-sync; then
    echo "Server khong chay duoc. Log gan nhat:" >&2
    journalctl -u linux-sync -n 20 --no-pager >&2
    exit 1
fi

echo "Server dang chay o cong 9000, du lieu luu o /var/lib/linux-sync/storage."
echo "Xem log: journalctl -u linux-sync -f"
echo "Lay ma de gui cho nhom: sudo cat /etc/linux-sync.env"
if command -v tailscale > /dev/null && address=$(tailscale ip -4 2>/dev/null); then
    echo "Dia chi Tailscale cua may nay: $address"
fi
