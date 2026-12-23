# sbpipe — Concurrent Stream Character Pipe Driver

Bài tập lớn môn Lập trình điều khiển thiết bị (`ELT3297`, VNU-UET).
Phát triển từ `simplebuf.c` (LAB 5) thành driver đường ống luồng (`stream pipe`) gồm 2 thiết bị độc lập (`/dev/sbpipe0`, `/dev/sbpipe1`), đồng bộ hóa bằng `spinlock_t`, `struct mutex` và `wait_queue_head_t`.

## 1. Cấu trúc repository
- `sbpipe.c`: Mã nguồn kernel module chính.
- `Makefile`: Biên dịch out-of-tree kernel module với `gcc-15`.
- `tests/test_basic.c`: Kiểm thử cơ bản (độc lập 2 node, FIFO, EOF, `O_NONBLOCK` read, `EFAULT`, `poll`, `lseek -> ESPIPE`).
- `tests/test_concurrent.c`: Stress test đa luồng 4 writer + 4 reader (bản tin 64 byte, checksum, bitmap phát hiện trùng/mất).
- `tests/run_tests.sh`: Script chạy toàn bộ bộ test, chèn mốc vào `/dev/kmsg`, kiểm tra `dmesg` sạch oops/BUG/WARNING.
- `logs/correct/`: Log nguyên bản của lần chạy cuối (`test_run.log`, `dmesg_suite.log`, `dmesg.log`).

## 2. Môi trường thực nghiệm
- **Host / Build:** Windows + Ubuntu WSL (`gcc-15`, kernel source `~/linux-5.15.163`).
- **Guest:** QEMU x86-64 (`uetsys`), kernel `5.15.163-edu`, 2 vCPU (`-smp 2`), RAM 1024 MB.
- **Lưu ý:** Sử dụng `class_create(THIS_MODULE, PIPE_DEV_NAME)` theo API của kernel 5.15.

## 3. Biên dịch (trên Ubuntu WSL)
```bash
cd ~/LDD-Labs/FinalProject/sbpipe
make clean && make
modinfo -F vermagic sbpipe.ko

gcc-15 -static -std=gnu11 -O2 -Wall -Wextra -o tests/test_basic tests/test_basic.c
gcc-15 -static -std=gnu11 -O2 -Wall -Wextra -pthread -o tests/test_concurrent tests/test_concurrent.c
```

## 4. Chuyển sang QEMU (trên Windows PowerShell)
```powershell
scp -P 2222 "\\wsl$\Ubuntu\home\administrator\LDD-Labs\FinalProject\sbpipe\sbpipe.ko" student@localhost:~/
scp -P 2222 "\\wsl$\Ubuntu\home\administrator\LDD-Labs\FinalProject\sbpipe\tests\test_basic" student@localhost:~/
scp -P 2222 "\\wsl$\Ubuntu\home\administrator\LDD-Labs\FinalProject\sbpipe\tests\test_concurrent" student@localhost:~/
scp -P 2222 "\\wsl$\Ubuntu\home\administrator\LDD-Labs\FinalProject\sbpipe\tests\run_tests.sh" student@localhost:~/
```

## 5. Nạp module và chạy toàn bộ kiểm thử (trên QEMU Guest)
```bash
chmod +x ~/test_basic ~/test_concurrent ~/run_tests.sh
VARIANT=correct STRESS_SEC=60 ~/run_tests.sh ~/sbpipe.ko
```
Kết quả và log kernel được lưu tự động tại `~/logs/correct/{test_run.log,dmesg_suite.log,dmesg.log}`.
Script trả về mã thoát `0` khi tất cả test case đều đạt và `dmesg` không có oops/BUG/WARNING.
