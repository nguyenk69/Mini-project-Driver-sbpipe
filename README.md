# sbpipe - Linux Character Device Driver

`sbpipe` là một Linux character device driver hoạt động giống pipe (FIFO), hỗ trợ hai thiết bị độc lập (`/dev/sbpipe0` và `/dev/sbpipe1`) sử dụng bộ đệm vòng (ring buffer) an toàn đa luồng.

## 1. Tính năng chính
- **Hai thiết bị độc lập:** `/dev/sbpipe0` và `/dev/sbpipe1` có bộ đệm và khóa riêng biệt.
- **Bộ đệm vòng (Ring Buffer):** Dung lượng mặc định `4096` byte, hỗ trợ quay vòng (wrap-around) giữ đúng thứ tự FIFO.
- **Đồng bộ hóa an toàn:** Sử dụng `mutex` riêng cho từng thiết bị và `wait_queue` cho luồng đọc/ghi (nhả khóa trước khi chờ để tránh deadlock).
- **Hỗ trợ đầy đủ thao tác file:**
  - `read()` / `write()` ở cả chế độ blocking và non-blocking (`O_NONBLOCK` trả `-EAGAIN`).
  - `lseek()` trả về `-ESPIPE` (chế độ stream).
  - `poll()` hỗ trợ `POLLIN`, `POLLOUT`, `POLLHUP`.
  - Xử lý tín hiệu gián đoạn (`-ERESTARTSYS` -> `EINTR`) và con trỏ user không hợp lệ (`-EFAULT`).
  - Quản lý vòng đời module an toàn (không cho `rmmod` khi thiết bị còn mở).

## 2. Cấu trúc thư mục
```text
.
├── Makefile                # Kbuild Makefile biên dịch sbpipe.ko
├── sbpipe.c                # Mã nguồn driver nhân Linux
├── tests/
│   ├── test_sbpipe.c       # Bộ kiểm thử TC01–TC20 (kèm stress test 4W+4R)
│   └── run_tests.sh        # Script tự động biên dịch, chạy test và kiểm tra dmesg
└── logs/
    ├── test_log.txt        # Log chi tiết kết quả chạy 60s ([DETAIL] + [PASS])
    └── dmesg_log.txt       # Log kernel trích từ journalctl
```

## 3. Yêu cầu môi trường
- Hệ điều hành: Linux (Ubuntu x86_64)
- Công cụ: `gcc`, `make`, `linux-headers-$(uname -r)`

## 4. Hướng dẫn biên dịch và chạy kiểm thử

**Biên dịch kernel module:**
```bash
make
```

**Chạy toàn bộ bộ kiểm thử tự động (TC01–TC20, stress test 60 giây):**
```bash
chmod +x tests/run_tests.sh
./tests/run_tests.sh 60
```
*(Kết quả kiểm thử được tự động lưu vào `test_log.txt`.)*

**Xuất log kernel (`dmesg_log.txt`):**
```bash
sudo dmesg | grep sbpipe > ~/sbpipe_project/dmesg_log.txt
```

## 5. Kết quả kiểm thử
- **Test chức năng & biên (TC01–TC20):** `20/20 PASSED` (0 failed).
- **Stress test 4W + 4R (60s):** `111,234,605` gói tin (64 byte/gói), `bad_checksum=0`, `bad_id=0`, `write_err=0` (không mất, trùng lặp hay trộn dữ liệu).
- **Kernel log (`dmesg`):** Sạch, chỉ ghi nhận sự kiện nạp/gỡ module (`loaded` / `unloaded`) và cảnh báo mặc định của *out-of-tree module*, không có `oops`, `BUG`, hay `WARNING`.

Chi tiết log kiểm thử xem tại thư mục `logs/`.
````
