# sbpipe — Character Device Driver hoạt động như Pipe

Module `sbpipe.ko` được phát triển từ driver `simplebuf.c` thành thiết bị luồng hoạt động như pipe, tạo tự động 2 thiết bị độc lập `/dev/sbpipe0` và `/dev/sbpipe1`, hỗ trợ đọc/ghi đồng thời nhiều luồng bằng ring buffer, `mutex`, wait queue, `O_NONBLOCK` và `poll()`.

## Cấu trúc thư mục

- `sbpipe.c`: Mã nguồn kernel module `sbpipe.ko`.
- `sbpipe_buggy.c`: Phiên bản cố ý vô hiệu hóa `mutex` (`sbpipe_buggy.ko`) dùng để kiểm chứng bộ test bắt được lỗi race condition (`TC18`).
- `Makefile`: Tệp biên dịch out-of-tree cho `sbpipe.ko` và `sbpipe_buggy.ko`.
- `test_sbpipe.c`: Chương trình kiểm thử viết bằng C (`pthreads`), kiểm tra các hành vi bắt buộc và stress test 4 luồng ghi + 4 luồng đọc trong 60 giây.
- `run_tests.sh`: Script duy nhất chạy toàn bộ bộ kiểm thử (tự động nạp/gỡ module, kiểm tra `dmesg`, trả về mã thoát `0` khi tất cả đạt).
- `README.md`: Hướng dẫn biên dịch và chạy kiểm thử.

## Nền tảng thử nghiệm

- **Môi trường thực thi:** QEMU (`x86_64`, kernel `5.15.163-edu`, 2 CPU SMP).
- **Môi trường biên dịch:** Máy host Ubuntu biên dịch out-of-tree đối chiếu cây mã nguồn kernel `linux-5.15.163` bằng `gcc-13`, sau đó chuyển sang QEMU qua `scp`.

## Hướng dẫn biên dịch

### 1. Biên dịch kernel module (`sbpipe.ko` và `sbpipe_buggy.ko`)

Trên máy host Ubuntu (nơi chứa cây mã nguồn kernel `~/linux-5.15.163`):

```bash
make clean && make CC=gcc-13
```

Nếu biên dịch trực tiếp với kernel hiện tại của máy Linux (không dùng `~/linux-5.15.163`), có thể ghi đè `KDIR`:

```bash
make KDIR=/lib/modules/$(uname -r)/build
```

### 2. Biên dịch chương trình kiểm thử (`test_sbpipe`)

```bash
gcc -O2 -Wall -Wextra -pthread -o test_sbpipe test_sbpipe.c
```

## Hướng dẫn triển khai và chạy kiểm thử trên QEMU

### 1. Chuyển tệp sang QEMU

Sao chép 4 tệp đầu ra (`sbpipe.ko`, `sbpipe_buggy.ko`, `test_sbpipe`, `run_tests.sh`) vào cùng một thư mục trên máy ảo QEMU qua `scp`, sau đó cấp quyền thực thi:

```sh
chmod +x run_tests.sh test_sbpipe
```

### 2. Nạp và gỡ module thủ công (tùy chọn)

```sh
# Nạp với dung lượng mặc định (capacity = 4096 byte)
sudo insmod ./sbpipe.ko

# Hoặc nạp với dung lượng tùy chỉnh (tối thiểu 64 byte)
sudo insmod ./sbpipe.ko capacity=128

# Gỡ module (chỉ thành công khi không còn tiến trình nào mở thiết bị)
sudo rmmod sbpipe
```

### 3. Chạy toàn bộ bộ kiểm thử tự động

Chạy toàn bộ các test case `TC01`–`TC17` (bao gồm stress test 4 writer + 4 reader trong 60 giây và kiểm tra `dmesg`):

```sh
sudo ./run_tests.sh 2>&1 | tee test_full.log
```

Script trả về mã thoát `0` khi tất cả test case đều đạt và `dmesg` không có `oops`, `BUG` hay `WARNING`.

### 4. Chạy kiểm thử phát hiện lỗi trên driver bỏ lock (`TC18`)

```sh
sudo ./run_tests.sh --buggy 2>&1 | tee test_buggy.log
```

Script nạp `sbpipe_buggy.ko`, chạy stress test 4W/4R và xác nhận bộ kiểm thử phát hiện được lỗi đồng thời (mất/trùng/hỏng gói).


