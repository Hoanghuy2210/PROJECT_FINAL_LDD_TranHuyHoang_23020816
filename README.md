# PROJECT_FINAL_LDD_TranHuyHoang_23020816
Bài tập lớn cuối kỳ - Lập trình điều khiển thiết bị - K1-2627
# sbpipe

Character device driver cho Linux hoạt động như một đường ống (pipe): nhiều tiến trình đọc và ghi cùng lúc, mỗi byte ghi vào được đọc ra đúng một lần, và các lần ghi từ 64 byte trở xuống không bao giờ bị trộn với dữ liệu của tiến trình khác. Driver phát triển từ `simplebuf.c` của Lab 5, làm cho bài tập lớn cuối kỳ môn Lập trình điều khiển thiết bị (HK I, 2026–2027).

Module `sbpipe.ko` tạo hai thiết bị `/dev/sbpipe0` và `/dev/sbpipe1`. Mỗi thiết bị có ring buffer, mutex và wait queue riêng nên hai thiết bị không ảnh hưởng nhau. Dung lượng buffer là tham số module `capacity` (mặc định 4096 byte).

## Môi trường đã dùng

| | |
|---|---|
| Máy chủ | Ubuntu chạy trong VirtualBox, biên dịch module bằng Kbuild với cây kernel `~/linux-5.15.163` |
| Máy ảo | QEMU x86-64, `-smp 3`, `-m 1024` (guest báo 963 MB) |
| Guest | Ubuntu 24.04 LTS, kernel 5.15.163 tự build, đăng nhập bằng user `student` |
| Kernel debug | `CONFIG_PROVE_LOCKING=y`, `CONFIG_DEBUG_SPINLOCK=y`, `CONFIG_DEBUG_MUTEXES=y`, `CONFIG_DEBUG_ATOMIC_SLEEP=y` (xem `logs/kernel_config.txt`); `dmesg_full.log` cũng có `Lock dependency validator: …` và `rcu: RCU lockdep checking is enabled.` |

Lệnh khởi động guest:

```bash
qemu-system-x86_64 \
  -m 1024 -smp 3 \
  -kernel ~/linux-5.15.163/arch/x86/boot/bzImage \
  -drive file=~/rootfs.img,format=raw,if=virtio \
  -append "root=/dev/vda rw console=ttyS0" \
  -device virtio-net,netdev=n1 \
  -netdev user,id=n1,hostfwd=tcp::2222-:22 \
  -nographic
```

Cổng 2222 của host được chuyển tới cổng 22 của guest, `Makefile` dùng cổng này để `scp` và `ssh`. Guest phải có ít nhất 2 CPU: `run_tests.sh` từ chối chạy nếu `nproc` nhỏ hơn 2, vì trên một CPU các race condition gần như không xảy ra.

Driver được biên dịch và kiểm thử trên kernel 5.15.163. Trong `sbpipe_init()` có một đoạn `#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)` để chọn dạng gọi `class_create()`, nhưng chạy thật chỉ có kernel 5.15.163. Nhánh kernel mới chỉ mới được biên dịch thử (không nạp): với kernel headers Ubuntu 6.8.0-155 và `W=1`, `sbpipe.ko` cùng ba bản lỗi biên dịch không có cảnh báo nào từ `sbpipe.c`.

## Các file

| File | Nội dung |
|---|---|
| `sbpipe.c` | Driver. Có ba biến thể lỗi cố ý, chọn bằng macro lúc biên dịch (xem phần kiểm thử đột biến) |
| `test_sbpipe.c` | 23 test hành vi (T01–T23) và 2 test stress (S01, S02), dùng pthreads |
| `run_tests.sh` | Script chạy trong guest: nạp module, chạy `test_sbpipe`, kiểm tra `rmmod`, kiểm tra `dmesg` |
| `Makefile` | Biên dịch module, build test, chép sang guest, chạy test, lấy log về |
| `TEST_CASES.md` | Mô tả từng test case và bảng đối chiếu với đặc tả |
| `logs/` | Log gốc: `tests_{final,nolock,sleep,recheck}.log`, `dmesg_{final,nolock,sleep,recheck}.log` và `dmesg_full.log` |

## Biên dịch và chạy

### 1. Kernel có bật kiểm tra debug

Đề yêu cầu `dmesg` không có cảnh báo từ lockdep hay kiểm tra sleep-in-atomic, nên kernel của guest cần bật các tùy chọn đó. Kiểm tra trên host:

```bash
grep -E "DEBUG_ATOMIC_SLEEP|DEBUG_MUTEXES|PROVE_LOCKING|DEBUG_SPINLOCK" ~/linux-5.15.163/.config
```

Nếu còn dòng `is not set` thì bật rồi build lại kernel:

```bash
cd ~/linux-5.15.163
scripts/config -e DEBUG_KERNEL -e DEBUG_ATOMIC_SLEEP -e DEBUG_MUTEXES -e DEBUG_SPINLOCK -e PROVE_LOCKING
make olddefconfig
make -j$(nproc) bzImage modules 2>&1 | tee build.log
```

Build lại mất khá lâu vì cấu hình đổi làm gần như cả kernel phải biên dịch lại. Sau đó tắt guest và chạy lại lệnh QEMU ở trên. Trong guest, `dmesg | grep -i lockdep` phải in ra dòng "Lock dependency validator". Module phải được build lại sau khi đổi cấu hình kernel (`make clean && make`), nếu không có thể không nạp được.

### 2. Build và chạy test

Các lệnh sau chạy trên host, trong thư mục chứa `Makefile`:

```bash
make              # tạo sbpipe.ko
make test         # build test_sbpipe, chép sang guest, chạy run_tests.sh
make logs         # lấy logs/tests_final.log và logs/dmesg_final.log về host
```

`make test` gọi `ssh` và `scp` nhiều lần nên sẽ hỏi mật khẩu của `student` vài lần, cộng thêm một lần cho `sudo` trong guest (không cài khóa SSH). `test_sbpipe` được link tĩnh (`-static`) nên không phụ thuộc thư viện của guest, guest không cần có `gcc`.

Với cấu hình mặc định (stress 60 s và 15 s), phần chạy trong guest mất khoảng ba phút. Khi sửa code có thể rút ngắn:

```bash
make test STRESS_SECS=5 BULK_SECS=3
```

### 3. Thứ tự chạy để lấy log nộp bài

Chạy một lượt sau khi boot guest mới (để `dmesg` bắt đầu sạch), bản driver đúng chạy **cuối cùng** để nó là "lần chạy cuối":

```bash
rm -rf logs
ssh -p 2222 student@127.0.0.1 'rm -rf ~/sbpipe/logs'   # xóa log cũ trong guest
make bug-nolock        # khoảng 3 phút, thất bại là đúng dự kiến
make bug-sleep         # khoảng 15 phút, thất bại là đúng dự kiến
make bug-recheck       # khoảng nửa phút, thất bại là đúng dự kiến
make test              # khoảng 3 phút, phải ra ALL TESTS PASSED
# trong guest (qua ssh hoặc cửa sổ QEMU):
sudo dmesg > ~/sbpipe/logs/dmesg_full.log
make logs              # lấy toàn bộ logs/ về host
```

`dmesg_full.log` là toàn bộ `dmesg` từ lúc boot guest, chứa cả ba lần chạy. `logs/` sẽ có thêm `tests_recheck.log` và `dmesg_recheck.log`. `dmesg_*.log` còn lại chỉ là phần `dmesg` phát sinh trong từng lần chạy.

Các biến của `Makefile`: `KDIR` (cây kernel, mặc định `~/linux-5.15.163`), `GUEST` (mặc định `student@127.0.0.1`), `PORT` (mặc định 2222), `RDIR` (thư mục trong guest, mặc định `~/sbpipe`), `STRESS_SECS`, `BULK_SECS`, `LOGTAG`. `make test` trả mã thoát của `run_tests.sh`: 0 khi mọi test đạt và `dmesg` sạch, khác 0 nếu có lỗi.

### 4. Chạy tay trong guest

```bash
sudo insmod sbpipe.ko                  # hoặc: sudo insmod sbpipe.ko capacity=100
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
cat /dev/sbpipe0 &                     # reader ngủ vì buffer rỗng
echo hello > /dev/sbpipe0              # reader thức dậy và in hello
sudo ./test_sbpipe                     # chạy tất cả test
sudo ./test_sbpipe T05 S01             # chỉ chạy vài test
sudo rmmod sbpipe
```

`/dev/sbpipe*` do devtmpfs tạo với quyền 600 của root, nên phải `chmod` nếu không chạy bằng root.

## Kiểm thử đột biến

Bộ test cần chứng minh được rằng nó bắt được lỗi đồng bộ thật. `sbpipe.c` có ba biến thể lỗi, cùng một mã nguồn, chọn khi biên dịch:

| Lệnh | Lỗi cố ý |
|---|---|
| `make bug-nolock` | `read`/`write` không lấy mutex (`-DSBPIPE_BUG_NOLOCK`), kèm một `udelay(3)` giữa lúc đọc `head`/`count` và lúc cập nhật để cửa sổ race đủ rộng |
| `make bug-recheck` | vòng `while` kiểm tra lại điều kiện sau khi thức bị đổi thành `if` (`-DSBPIPE_BUG_NORECHECK`): reader/writer tin rằng thức dậy nghĩa là điều kiện đã đúng |
| `make bug-sleep` | `wait_event_interruptible()` được gọi khi vẫn đang giữ mutex (`-DSBPIPE_BUG_SLEEP_LOCKED`), phía đánh thức không lấy được lock |

Các lệnh này build bản lỗi, chạy bộ test trên guest, rồi build lại bản sạch. Cuối mỗi lệnh `make` in `Error 2 (ignored)`: đó là bộ test thất bại như dự kiến, không phải lỗi của `make`. Log nằm ở `tests_nolock.log`, `tests_sleep.log` và `tests_recheck.log`, lấy về bằng `make logs`. `bug-nolock` mất khoảng ba phút, `bug-recheck` khoảng nửa phút, `bug-sleep` khoảng mười sáu phút vì nhiều test chờ hết `alarm()` mới bị coi là thất bại. Nếu sau `bug-sleep` guest còn tiến trình bị kẹt thì khởi động lại guest.

## Kết quả

Bốn lần chạy dưới đây nằm trong **cùng một lần boot guest** (`logs/dmesg_full.log`, từ 0 đến 2087 s) và được chạy theo thứ tự `bug-nolock` (18:40), `bug-recheck` (18:43), `bug-sleep` (18:46), cuối cùng là bản đúng (19:03, ngày 21/12/2026). Chi tiết từng test trong `TEST_CASES.md`. Bằng chứng biên dịch và cấu hình kernel: `logs/build.log` (chỉ có một thông báo của Kbuild về khác biệt bản vá gcc 13.3.0, không có cảnh báo nào từ `sbpipe.c`), `logs/build_test.log` (rỗng: `gcc -Wall -Wextra` không cảnh báo) và `logs/kernel_config.txt`.

### Driver đúng (`tests_final.log`, stress 60 s và 15 s)

| Hạng mục | Kết quả |
|---|---|
| Test hành vi T01–T23, capacity 4096 | 23/23 đạt |
| S01, stress bản ghi 61 byte | đạt. dev0 ghi và đọc đúng 993 996 bản ghi, dev1 1 026 521. Cả hai: lost = 0, dup = 0, checksum hỏng = 0, header sai = 0, `read` ngắn = 0, vi phạm FIFO = 0, lỗi `read`/`write` = 0 |
| S02, stress ghi 65–1500 byte | đạt. dev0 ghi và đọc 55 904 550 byte, dev1 67 779 962 byte, số byte từng giá trị khớp tuyệt đối |
| `rmmod` khi còn file mở | bị từ chối (`rmmod: ERROR: Module sbpipe is in use`, `refcnt=2`) |
| `rmmod` sau khi đóng hết | thành công, không còn module, node, class, major |
| `insmod capacity=10` | bị từ chối (`sbpipe: capacity must be 64..1048576, got 10`), không để lại gì |
| T01–T23 chạy lại với `capacity=100` | 23/23 đạt |
| `dmesg` của lần chạy | 5 dòng, đều của `sbpipe` (loaded, unloaded, từ chối `capacity=10`, loaded, unloaded). Không có BUG, WARNING, Oops hay cảnh báo lockdep |

Tổng kết cuối log: `SUMMARY: 25 passed, 0 failed` rồi `ALL TESTS PASSED`. Phần chạy trong guest mất khoảng 3 phút (từ 1899 s đến 2087 s theo đồng hồ kernel).

Tốc độ stress khoảng 16–17 nghìn bản ghi mỗi giây trên mỗi thiết bị, thấp vì guest chạy trên QEMU và kernel bật lockdep. Số lần ghi/đọc vẫn đủ lớn để bắt race, như bản `bug-nolock` cho thấy.

### Ba bản lỗi cố ý

| Biến thể | Test thất bại (capacity 4096) | Dấu hiệu trong log |
|---|---|---|
| `bug-nolock` (stress 20 s, 10 s) | T22, T23, S01, S02 | T22 vòng 9: 6 reader cùng trả về sau một lần ghi 1 byte. S01 dev0: ghi 498 700 bản ghi, đọc nguyên vẹn 74 600, mất 487 731, trùng 63 631, 4 341 021 lần sai checksum, 3 648 lần sai thứ tự FIFO, cả 4 reader không bao giờ thấy EOF. S02: `dev0 reader HUNG` |
| `bug-recheck` (stress 10 s, 5 s) | T22, T23, S01 | T22 vòng 8: 3 reader trả về; T23 vòng 0: `writer 0 wrote 0 instead of 20`. S01: dev0 mất 7, dev1 mất 102, mỗi thiết bị có 3 lần `write` trả số byte khác 61 (`wr_err=3`). S02 vẫn đạt |
| `bug-sleep` (stress 10 s, 5 s) | T05, T06, T08, T09, T13, T22, T23, S01, S02 | các test bị `alarm()` ngắt (`killed by signal 14`). S01: cả 4 writer của dev0 `HUNG`, `wrote=0 read=0`. S02: `dev0 writer HUNG`. Cả lần chạy mất khoảng 16 phút vì mỗi test treo phải chờ hết `alarm()` |

Với `capacity=100`, các bản lỗi thất bại ở T22, T23 (`bug-nolock`, `bug-recheck`) và T05, T06, T08, T09, T13, T22, T23 (`bug-sleep`), nên M04 thất bại ở cả ba. `dmesg` của cả ba bản vẫn sạch (D01 đạt), xem phân tích trong `TEST_CASES.md`.

### `dmesg_full.log`

Đây là toàn bộ `dmesg` của lần boot (496 dòng, 0 đến 2087 s), và nó chứa đúng bốn lần nạp `sbpipe` với `capacity=4096`, ứng với bốn log ở trên (không còn lần chạy nào khác). Quét toàn bộ file không thấy BUG, WARNING, Oops, Call Trace, cảnh báo lockdep, `sleeping function called` hay hung task. Dòng duy nhất khớp chữ "warning" là thông báo của `systemd` lúc boot về IP firewall. Hai dòng `kworker/dying (...) used greatest stack depth` (trong lúc chạy `bug-sleep`) là thông báo thống kê của kernel, không phải lỗi.

## Thiết kế

Mỗi thiết bị là một `struct sbpipe_dev`:

```c
struct mutex lock;           // bảo vệ mọi trường bên dưới
wait_queue_head_t rq, wq;    // reader chờ dữ liệu/EOF, writer chờ chỗ trống
u8 *buf; size_t cap;         // ring buffer
size_t head, count;          // chỉ số byte cũ nhất, số byte đang chứa
unsigned int nwriters;       // số file đang mở có quyền ghi
```

Bất biến, luôn đúng mỗi khi không ai đang giữ `lock`:

- `0 <= count <= cap` và `0 <= head < cap`
- các byte hợp lệ là `buf[(head + i) % cap]` với `0 <= i < count`, byte cũ nhất ở `i = 0`
- `nwriters` bằng số file đang mở với `FMODE_WRITE`

Dùng mutex chứ không dùng spinlock vì `read` và `write` gọi `copy_to_user`/`copy_from_user` khi đang giữ lock, mà hai hàm này có thể gặp page fault và ngủ. Driver không tự dùng spinlock nào.

Trình tự khi phải chờ (hàm `sb_wait_readable` và `sb_wait_writable`): lấy lock, kiểm tra điều kiện, nếu chưa thỏa thì nhả lock, gọi `wait_event_interruptible()`, lấy lại lock và kiểm tra lại điều kiện trong vòng `while`. Tiến trình không bao giờ ngủ khi đang giữ `lock`. Bên đổi trạng thái (read, write, release) cập nhật `head`/`count`/`nwriters` trước, nhả lock rồi mới `wake_up_interruptible()`, và `wait_event` kiểm tra điều kiện sau khi đã xếp mình vào hàng đợi, nên không mất lần đánh thức nào. Nếu có signal thì hàm trả `-ERESTARTSYS` và lock đã được nhả.

`read`:
- Buffer có dữ liệu: trả `min(len, count)` byte từ `head`, có xử lý quấn vòng bằng hai lần `copy_to_user`.
- Rỗng và `nwriters == 0`: trả 0.
- Rỗng và còn writer: `O_NONBLOCK` thì `-EAGAIN`, không thì ngủ.

`write`:
- `len <= 64`: cần đủ `len` byte trống mới ghi, nếu không thì ngủ (hoặc `-EAGAIN`). Nhờ vậy lần ghi nguyên tử, ghi trọn gói dưới một lần giữ lock nên không thể bị xen kẽ.
- `len > 64`: chỉ cần 1 byte trống, ghi `min(len, chỗ trống)` byte và trả số byte đã ghi, có thể ít hơn `len`.

`-EFAULT` không làm hỏng buffer. `write` chép dữ liệu vào vùng trống rồi mới tăng `count`. `read` chỉ tăng `head` và giảm `count` sau khi cả hai lần `copy_to_user` thành công. Vì vậy một lần lỗi chỉ để lại dữ liệu rác trong vùng trống, nội dung có thể đọc được không đổi.

`poll`: báo `EPOLLIN | EPOLLRDNORM` khi `count > 0` hoặc khi không còn writer (khi đó `read` trả 0 ngay, nên coi là đọc được để báo EOF), `EPOLLOUT | EPOLLWRNORM` khi còn ít nhất 1 byte trống, và thêm `EPOLLHUP` khi không còn writer. `poll` đọc `count` và `nwriters` bằng `READ_ONCE` mà không lấy lock, để nó không bao giờ bị chặn bởi một tiến trình đang ngủ.

`open` gọi `stream_open()` và driver không định nghĩa `.llseek`, nên `lseek()` và `pread()` trả `-ESPIPE`. `file_operations` và `cdev` đều đặt `.owner = THIS_MODULE`, nhờ đó khi còn file mở thì `rmmod` bị từ chối. `sbpipe_init()` kiểm tra `capacity` trong khoảng 64..1048576 (không hợp lệ thì `-EINVAL`) và dọn theo thứ tự ngược lại bằng `goto` nếu một bước bị lỗi giữa chừng.

## Cách driver hiểu và áp dụng đặc tả

- **`write` khi buffer đầy** (đặc tả: ngủ cho đến khi reader giải phóng chỗ): driver ngủ trên `wq` (hoặc trả `-EAGAIN` với `O_NONBLOCK`) và được đánh thức bởi mỗi lần `read` thành công. Driver không theo dõi số reader, nên không có trường hợp đặc biệt cho "không còn reader".
- **`write` từ 64 byte trở xuống:** cần đủ `len` byte trống mới ghi, ghi trọn gói dưới một lần giữ lock (không bao giờ xen kẽ, không bao giờ ghi một phần). **`write` trên 64 byte:** ghi `min(len, chỗ trống)` byte và trả số byte đã ghi, giống `write()` trên pipe; chương trình gọi lặp lại nếu muốn ghi hết (`test_sbpipe` đã tính tới việc này).
- **`poll`:** `EPOLLIN | EPOLLRDNORM` khi có dữ liệu hoặc khi hết writer (EOF), `EPOLLOUT | EPOLLWRNORM` khi còn ít nhất 1 byte trống, thêm `EPOLLHUP` khi hết writer. Đọc trạng thái bằng `READ_ONCE`, không lấy lock.
- **`open`/`release`** dùng `mutex_lock()` không ngắt được vì rất ngắn và không bao giờ giữ qua một lần ngủ; chỉ `read`/`write` dùng `mutex_lock_interruptible()`.
- **Số thiết bị** là 2 (`NDEVS`), theo đặc tả.

## Cảnh báo biên dịch

Module biên dịch bằng cờ chuẩn của Kbuild cộng `-Wall -Wno-unused-parameter`, không có cảnh báo nào từ `sbpipe.c`. `-Wno-unused-parameter` để tránh cảnh báo cho các tham số `inode` và `ppos` mà các hàm của `file_operations` buộc phải khai báo nhưng không dùng. Khi thử thêm `-Wextra` cho module, các cảnh báo xuất hiện nằm trong header của kernel (`-Wtype-limits`), không nằm trong `sbpipe.c`, nên không đưa `-Wextra` vào `Makefile`. `test_sbpipe.c` biên dịch với `-Wall -Wextra -O2` và không có cảnh báo.

Khi build, `modpost` có thể in dòng "You may get many unresolved symbol warnings" nếu cây kernel chưa được build đầy đủ. Đó là thông báo của cây kernel, không liên quan tới code.

