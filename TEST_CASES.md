# Thiết kế kiểm thử sbpipe

Tài liệu này mô tả từng test case của `test_sbpipe.c` và `run_tests.sh`, đối chiếu chúng với đặc tả của đề, rồi ghi lại kết quả của bốn lần chạy: driver đúng và ba bản lỗi cố ý `bug-nolock`, `bug-recheck`, `bug-sleep`. Log gốc nằm trong `logs/`.

## 1. Mã yêu cầu

Cột "Yêu cầu" trong log (`R1`, `S4`, `C1`...) dùng các mã dưới đây. `R` đánh số theo 11 dòng của bảng đặc tả hành vi.

| Mã | Nội dung trong đề |
|---|---|
| R1 | `read()` khi có dữ liệu: trả tối đa số byte yêu cầu, byte cũ nhất trước, xóa khỏi buffer |
| R2 | `read()` khi rỗng và còn writer: ngủ đến khi có dữ liệu |
| R3 | `read()` khi rỗng và hết writer: trả 0 |
| R4 | `write()` khi còn chỗ: ghi nhiều byte nhất có thể, trả số byte đã ghi |
| R5 | `write()` khi đầy: ngủ đến khi có chỗ |
| R6 | `write()` từ 64 byte trở xuống: nguyên tử, không xen kẽ |
| R7 | `O_NONBLOCK`: lẽ ra phải ngủ thì trả `-EAGAIN` |
| R8 | bị signal khi đang ngủ: thoát an toàn, trả `-ERESTARTSYS` |
| R9 | con trỏ user sai: `-EFAULT`, buffer giữ nguyên |
| R10 | `poll()`: báo đọc được khi có dữ liệu, ghi được khi còn chỗ |
| R11 | `rmmod` bị từ chối khi còn file mở, gỡ sạch khi đã đóng hết |
| S1 | một module duy nhất `sbpipe.ko` |
| S2 | tự tạo hai node `/dev/sbpipe0`, `/dev/sbpipe1` (major động, cdev, class, device) |
| S3 | mỗi thiết bị có buffer, lock, wait queue riêng; dung lượng là tham số `capacity` |
| S4 | `stream_open()`, `lseek()` trả `-ESPIPE` |
| C1 | mỗi byte ghi vào được đọc ra đúng một lần, không trộn dữ liệu |
| C2 | không ngủ khi giữ spinlock; không ngủ khi giữ lock mà phía đánh thức cần; kiểm tra lại điều kiện sau khi thức |
| C3 | `dmesg` không có oops, BUG, WARNING |

## 2. Cách các test chạy

`test_sbpipe` chạy từng test trong một tiến trình con riêng, có `alarm()` bảo vệ. Nếu driver bị deadlock thì test đó bị kill bằng `SIGALRM` và được báo là thất bại (`killed by signal 14`) chứ không làm treo cả bộ test. Trước mỗi test, hai thiết bị được đọc cho hết dữ liệu còn sót lại (có giới hạn 4 MiB để không lặp vô tận khi driver hỏng trạng thái).

`CAP` là dung lượng buffer, được đọc từ `/sys/module/sbpipe/parameters/capacity` lúc bắt đầu, nên các test chạy được với mọi `capacity` hợp lệ. `run_tests.sh` chạy T01–T23 hai lần, với `capacity=4096` và `capacity=100`.

T22 và T23 không dùng mốc cố định: chờ tới khi có người xong (tối đa 2 s) rồi chờ thêm 100 ms để đếm số người đã trả về. Hai ngưỡng thời gian dùng chung cho các test có ngủ: một thao tác được coi là "đang ngủ" nếu sau 300 ms vẫn chưa trả về, và "đã được đánh thức" nếu trả về trong vòng 2 giây. Các ngưỡng này chọn theo thực nghiệm trên guest QEMU, nếu chạy trên máy rất chậm thì có thể cần nới.

Ba quyết định thiết kế ảnh hưởng đến việc viết test:

- `write` từ 64 byte trở xuống ghi trọn gói hoặc không ghi gì. Khi chỗ trống ít hơn số byte cần ghi, nó ngủ (hoặc `-EAGAIN` nếu `O_NONBLOCK`) chứ không ghi một phần. Đây là cách hiểu "trong mọi trường hợp" của R6.
- `write` trên 64 byte chỉ cần 1 byte trống, ghi được bao nhiêu thì ghi rồi trả số byte đã ghi (R4).
- `poll` báo ghi được khi còn ít nhất 1 byte trống; khi hết writer báo `POLLIN | POLLHUP` (read trả 0 ngay).

## 3. Danh sách test case

Cột "Đạt khi" là tiêu chí khách quan, mỗi ý tương ứng một lệnh `CHECK` trong code.

### 3.1. Đọc, ghi, ngủ, O_NONBLOCK

| ID | Yêu cầu | Điều kiện ban đầu | Các bước | Kết quả mong đợi | Đạt khi |
|---|---|---|---|---|---|
| T01 | R1 | `/dev/sbpipe0` rỗng; một fd ghi, một fd đọc (blocking) | ghi `0123456789`; `read(4)`; `read(32)` | lần 1 được `0123`, lần 2 được `456789` | `read` đầu trả 4 byte đúng `0123`; `read` sau trả 6 byte đúng `456789` và không ngủ để chờ đủ 32 byte |
| T02 | R1 | dev0 rỗng; một fd ghi, hai fd đọc (fd thứ hai `O_NONBLOCK`) | ghi 8 byte; fd đọc 1 đọc 8 byte; fd đọc 2 đọc | byte đã đọc bị xóa, fd 2 không thấy gì | `read` ở fd 1 trả 8; `read` ở fd 2 trả `-1`, `errno == EAGAIN` |
| T03 | R1, R4 | dev0 rỗng; fd ghi `O_NONBLOCK` | 3000 vòng, mỗi vòng ghi `k` byte ngẫu nhiên (không quá chỗ trống) rồi đọc `j` byte ngẫu nhiên (không quá số đang có), so từng byte với mẫu `i*7+3`. Seed cố định 12345 | thứ tự FIFO đúng, số byte đúng, qua nhiều lần quấn vòng | mọi `write` trả đúng `k`, mọi `read` trả đúng `j`, mọi byte đúng vị trí; tổng số byte đã chuyển lớn hơn `8 * CAP` |
| T04 | R3 | dev0 rỗng; chỉ có một fd `O_RDONLY`, không có writer nào | `read(1)` hai lần | trả 0 ngay | cả hai `read` trả 0 (nếu treo thì test bị `alarm()` kill) |
| T05 | R2, C2 | dev0 rỗng; một fd ghi đang mở | luồng nền `read(16)` blocking; sau 300 ms luồng chính `write("hello")` | reader ngủ, rồi được đánh thức; `write` không bị chặn bởi reader đang ngủ | `read` chưa trả về sau 300 ms; `write` xong dưới 500 ms; reader nhận 5 byte `hello` trong 2 s |
| T06 | R3 | dev0 rỗng | ghi `abc`, đóng fd ghi, đọc hai lần. Sau đó mở lại fd ghi, cho luồng nền `read` ngủ, rồi đóng fd ghi | còn dữ liệu thì trả dữ liệu trước rồi mới 0; reader đang ngủ được đánh thức khi writer cuối đóng | `read` thứ nhất trả 3, thứ hai trả 0; reader ngủ ít nhất 300 ms rồi trả 0 trong 2 s sau `close` |
| T07 | R4 | dev0 rỗng; fd ghi `O_NONBLOCK` | `write(CAP+500)`; `write(100)`; đọc hết; `write(CAP-10)`; `write(100)` | ghi được `CAP`, rồi `-EAGAIN`; sau đó ghi được `CAP-10`, rồi chỉ ghi được 10 | các giá trị trả về đúng như vậy; nội dung đọc lại khớp mẫu từng byte |
| T08 | R5 | dev0 đầy đúng `CAP` byte | luồng nền `write(100)` blocking; sau 300 ms luồng chính `read(40)` | writer ngủ; có 40 byte trống thì writer được thức và ghi 40 byte | `write` chưa trả về sau 300 ms; sau `read` trả về trong 2 s với đúng 40 |
| T09 | R6 | dev0 chứa `CAP-10` byte (còn đúng 10 byte trống); một fd ghi `O_NONBLOCK`, một fd ghi blocking | `write(20)` ở fd `O_NONBLOCK`; luồng nền `write(20)` blocking; `read(5)`; `read(5)`; đọc hết | `-EAGAIN`; writer blocking ngủ khi còn 10 và 15 byte trống, ghi đủ 20 byte khi đủ chỗ, 20 byte nằm liền nhau | `write` non-blocking trả `-EAGAIN`; writer không ghi 10 byte nào khi chưa đủ chỗ; sau khi đủ 20 byte trống trả đúng 20; 20 byte đọc lại liền nhau, tổng số byte trong buffer đúng |
| T10 | R7 | dev0; có fd `O_NONBLOCK` | `read` khi rỗng còn writer; làm đầy rồi `write`; đóng writer, đọc hết, `read` | `-EAGAIN`; `-EAGAIN`; `0` | đúng ba kết quả đó. Trường hợp hết writer phải trả 0 chứ không phải `-EAGAIN` |

### 3.2. Signal, con trỏ sai, poll

| ID | Yêu cầu | Điều kiện ban đầu | Các bước | Kết quả mong đợi | Đạt khi |
|---|---|---|---|---|---|
| T11 | R8 | dev0 rỗng, writer đang mở; handler `SIGUSR1` đăng ký không có `SA_RESTART` | luồng phụ gửi `SIGUSR1` sau 200 ms; luồng chính `read` | `read` bị ngắt | `read` trả `-1`, `errno == EINTR` (kernel đổi `-ERESTARTSYS` thành `EINTR` vì không có `SA_RESTART`); handler chạy đúng 1 lần; sau đó vẫn ghi rồi đọc được (lock không bị rò) |
| T12 | R8 | dev0 đầy; handler như T11 | như T11 nhưng với `write` | `write` bị ngắt | `write` trả `-1`, `EINTR`; sau đó `read` được |
| T13 | R8 | dev0 rỗng, handler có `SA_RESTART` | `SIGUSR1` sau 150 ms; ghi `restart` từ luồng khác sau 450 ms; luồng chính `read` | kernel tự gọi lại `read` sau signal, rồi trả dữ liệu | `read` trả 7 byte `restart`, không lỗi `EINTR`; handler đã chạy. Chứng tỏ driver trả `-ERESTARTSYS` |
| T14 | R9 | dev0 chứa `0123456789` | `read` vào con trỏ `PROT_NONE`; vào `NULL`; vào buffer nằm vắt qua ranh giới trang hợp lệ/không hợp lệ; sau đó `read` bình thường | ba lần `-EFAULT`, dữ liệu còn nguyên | ba lần `-1`/`EFAULT`; `read` bình thường sau đó trả đủ 10 byte đúng nội dung |
| T15 | R9 | dev0 rỗng | `write` từ con trỏ `PROT_NONE` (10 byte), `NULL` (100 byte), buffer nửa hợp lệ (60 byte, nửa sau nằm trong trang `PROT_NONE`); `read` non-blocking; `write("ABCDE")`; `write` từ con trỏ sai lần nữa; `read` | ba lần `-EFAULT`, không byte nào được lưu | ba lần `EFAULT`; `read` non-blocking sau đó trả `-EAGAIN`; cuối cùng buffer chứa đúng `ABCDE` |
| T16 | R10 | một fd `O_RDWR \| O_NONBLOCK` trên dev0 rỗng | `poll(timeout 0)` ở bốn trạng thái: rỗng; có 1 byte; đầy; sau khi đọc 1 byte từ trạng thái đầy | cờ báo đúng từng trạng thái | rỗng: không `POLLIN`, có `POLLOUT`; có dữ liệu: có `POLLIN`; đầy: không `POLLOUT`, vẫn `POLLIN`; còn 1 byte trống: có lại `POLLOUT` |
| T17 | R10 | dev0 | (a) `poll(POLLIN)` ngủ trên buffer rỗng, rồi `write`. (b) làm đầy, `poll(POLLOUT)` ngủ, rồi `read(1)`. (c) buffer rỗng, `poll(POLLIN)` của reader ngủ, rồi đóng writer cuối | `poll` được đánh thức trong cả ba trường hợp | mỗi `poll` chưa trả về sau 300 ms, rồi trả về trong 2 s với `POLLIN` (a), `POLLOUT` (b), `POLLIN | POLLHUP` (c), sau đó `read` trả 0 |

### 3.3. Cấu trúc

| ID | Yêu cầu | Điều kiện ban đầu | Các bước | Kết quả mong đợi | Đạt khi |
|---|---|---|---|---|---|
| T18 | S4 | module đã nạp | trên cả hai thiết bị: `lseek(SEEK_SET)`, `lseek(SEEK_CUR)`, `lseek(SEEK_END)`, `pread` | `-ESPIPE` | cả bốn lời gọi trả `-1`, `errno == ESPIPE`, trên cả hai thiết bị |
| T19 | S2 | module đã nạp | `stat` hai node; kiểm tra `/sys/class/sbpipe/sbpipe{0,1}/dev`; đọc `/proc/devices` | hai char device cùng major, minor liền nhau | cả hai là `S_ISCHR`; cùng major; minor của dev1 bằng minor của dev0 cộng 1; có mục sysfs; `/proc/devices` có dòng `sbpipe` với đúng major đó |
| T20 | S3 | cả hai thiết bị rỗng | ghi `ZERO` vào dev0; đọc dev1; làm đầy dev0; ghi `ONE` vào dev1; đóng writer của dev1; đọc dev1 rồi dev0 | hai thiết bị không dùng chung trạng thái | dev1 không thấy dữ liệu của dev0; dev1 ghi được khi dev0 đầy; dev1 hết writer thì `read` trả 0 dù dev0 còn writer; dev0 vẫn giữ nguyên dữ liệu của nó |
| T21 | S3 | module nạp với `capacity=N` | làm đầy từng thiết bị bằng `write` non-blocking, đếm byte | mỗi thiết bị chứa đúng N byte | cả hai đo được bằng giá trị đọc từ `/sys/module/sbpipe/parameters/capacity` |
| T22 | R2, C2 | dev0 rỗng; 6 reader (6 fd) cùng ngủ, một fd ghi mở | mỗi vòng (60 vòng): `write(1 byte)`, chờ tới khi có reader xong (tối đa 2 s) rồi thêm 100 ms, đếm reader đã trả về; rồi đóng writer cuối và join | một lần ghi đánh thức cả 6 nhưng chỉ một reader lấy được byte, 5 reader còn lại phải ngủ lại | mỗi vòng có đúng 1 reader trả về, nó nhận 1 byte `A`; 5 reader còn lại chỉ trả về (0) sau khi writer cuối đóng |
| T23 | R5, C2 | dev0 đầy; 6 writer (20 byte, ghi nguyên tử) cùng ngủ | mỗi vòng (60 vòng): `read(20)`, chờ tới khi có writer xong (tối đa 2 s) rồi thêm 100 ms, đếm writer đã trả về; rồi `read(20)` lặp lại cho tới khi mọi writer xong | một lần đọc đánh thức cả 6 nhưng chỉ đủ chỗ cho một writer, các writer còn lại phải ngủ lại | mỗi vòng có đúng 1 writer trả về sau lần `read` đầu; mọi writer cuối cùng đều ghi trọn 20 byte (không writer nào trả 0) |

### 3.4. Stress

Hai test stress chạy trên cả hai thiết bị cùng lúc, mỗi thiết bị 4 luồng ghi và 4 luồng đọc (tổng 16 luồng). Các fd ghi được mở trước các fd đọc để reader không gặp EOF sớm.

| ID | Yêu cầu | Điều kiện ban đầu | Các bước | Kết quả mong đợi | Đạt khi |
|---|---|---|---|---|---|
| S01 | C1, R6 | hai thiết bị rỗng; `STRESS_SECS` (mặc định 60 s) | mỗi lần `write` là một bản ghi 61 byte: `'S' 'B'`, số thiết bị, số writer, `seq` (4 byte), payload suy ra từ `seq` và writer, FNV-1a (4 byte). Reader đọc đúng 61 byte mỗi lần và kiểm tra. Bitmap theo từng writer ghi lại các `seq` đã đọc. Hết giờ, writer đóng fd, reader đọc tới EOF | không mất, không trùng, không trộn. 61 không chia hết `capacity` nên bản ghi hay bị quấn qua cuối ring; vì ghi nguyên tử nên mỗi `read` 61 byte phải trả đúng một bản ghi nguyên vẹn | với từng thiết bị: số bản ghi đọc bằng số đã ghi; `lost` = 0 (mọi `seq` từ 0 tới số đã ghi đều có trong bitmap); `dup` = 0; checksum hỏng = 0; header sai = 0; `read` ngắn (khác 61 byte) = 0; `seq` của từng writer không bao giờ đi lùi trong cùng một reader; `read`/`write` không lỗi; mọi luồng kết thúc trong 20 s sau khi hết giờ |
| S02 | C1, R4 | hai thiết bị rỗng; `BULK_SECS` (mặc định 15 s) | writer ghi khối ngẫu nhiên 65–1500 byte (không nguyên tử, có thể bị ghi một phần), reader đọc khối ngẫu nhiên 1–2000 byte. Mỗi cặp (thiết bị, writer) ghi một giá trị byte riêng (`0x11`–`0x14` cho dev0, `0x21`–`0x24` cho dev1). Reader đếm số lần gặp từng giá trị byte | số byte đọc của từng giá trị bằng số byte writer đó đã ghi (tính theo giá trị `write` trả về) | với mọi giá trị byte từ 0 đến 255: số đọc bằng số ghi, kể cả các giá trị không writer nào dùng (phải bằng 0); tổng ghi khác 0; mọi luồng kết thúc đúng hạn |

### 3.5. Vòng đời module và `dmesg` (trong `run_tests.sh`)

| ID | Yêu cầu | Điều kiện ban đầu | Các bước | Kết quả mong đợi | Đạt khi |
|---|---|---|---|---|---|
| M00 | S1 | module chưa nạp | `insmod ./sbpipe.ko` | nạp thành công, hai node xuất hiện | `insmod` trả 0 |
| M01 | R11 | module đang nạp, một fd mở (`exec 3<>/dev/sbpipe0`) | `rmmod sbpipe` | bị từ chối | `rmmod` trả lỗi |
| M01b | R11 | như M01 | đọc `/sys/module/sbpipe/refcnt` | đếm tham chiếu khác 0 | `refcnt >= 1` |
| M02 | R11, S2 | sau khi đóng fd | `rmmod sbpipe` | gỡ được, không để lại gì | `rmmod` thành công; không còn dòng `sbpipe` trong `lsmod` và `/proc/devices`; không còn `/sys/class/sbpipe`, `/dev/sbpipe0`, `/dev/sbpipe1`, `/sys/module/sbpipe` |
| M03 | S3 | module chưa nạp | `insmod ./sbpipe.ko capacity=10` | bị từ chối, không để lại gì | `insmod` trả lỗi; điều kiện "không còn dấu vết" như M02 |
| M04 | tất cả R, S | nạp với `capacity=100` (nhỏ, lẻ) | chạy lại T01–T23 | như với `capacity=4096` | cả 23 test đạt |
| M05 | R11 | sau M04 | `rmmod sbpipe` | gỡ sạch | như M02 |
| D01 | C3 | toàn bộ lần chạy | so `dmesg` trước và sau, tìm `BUG:`, `kernel BUG`, `WARNING:`, `Oops`, `Call Trace:`, `general protection fault`, các cảnh báo lockdep, `sleeping function called`, `scheduling while atomic`, `blocked for more than` (hung task), `soft lockup`, `rcu: INFO`, hỏng danh sách/refcount | không có dòng nào khớp | không có dòng nào khớp mẫu |

## 4. Đối chiếu yêu cầu và test

| Yêu cầu | Test |
|---|---|
| R1 | T01, T02, T03 |
| R2 | T05, T22 |
| R3 | T04, T06, T10 |
| R4 | T03, T07, S02 |
| R5 | T08, T23 |
| R6 | T09, S01 |
| R7 | T10 |
| R8 | T11, T12, T13 |
| R9 | T14, T15 |
| R10 | T16, T17 |
| R11 | M01, M01b, M02, M05 |
| S1 | M00 |
| S2 | T19, M02 |
| S3 | T20, T21, M03, M04 |
| S4 | T18 |
| C1 | S01, S02, T03 |
| C2 | T05, T08, T09, T13, T22, T23, D01 (xem ghi chú bên dưới) |
| C3 | D01 |

C2 có ba ý và chúng được kiểm tra khác nhau:

- Không ngủ khi giữ spinlock: driver không tự dùng spinlock, và kernel guest bật lockdep (`PROVE_LOCKING`) nên các vi phạm khóa sẽ được in vào `dmesg`; D01 kiểm tra `dmesg` có `BUG: sleeping function called from invalid context` hay không. Lưu ý: không bản lỗi nào trong số ba bản lỗi cố ý làm D01 thất bại, nên D01 chưa được chứng minh bắt được lỗi.
- Không ngủ khi giữ lock mà phía đánh thức cần: T05, T08, T09, T13 chỉ đạt khi writer (hoặc reader) lấy được lock trong lúc đối phương đang ngủ. Bản `bug-sleep` làm cố ý vi phạm đúng điều này và chính các test đó thất bại (xem mục 6).
- Kiểm tra lại điều kiện sau khi thức: T22 (phía reader) và T23 (phía writer). Một lần đánh thức làm 6 tiến trình cùng dậy nhưng chỉ đủ dữ liệu hoặc chỗ trống cho một; các tiến trình còn lại phải quay về ngủ thay vì trả 0 hay trả rỗng. Cửa sổ race hẹp nên mỗi test lặp 60 vòng. Chứng minh test có tác dụng bằng bản `bug-recheck` (đổi `while` thành `if`): T22 và T23 thất bại trên bản đó (kết quả ở mục 6.2). S01 và S02 cũng kiểm tra gián tiếp.

## 5. Kết quả

Nguồn: `logs/`. Bốn lần chạy cùng nằm trong một lần boot guest (xem `dmesg_full.log`): `bug-nolock` (18:40), `bug-recheck` (18:43), `bug-sleep` (18:46) và bản đúng (19:03), ngày 21/12/2026. Cột "đúng" chạy với `STRESS_SECS=60`, `BULK_SECS=15`; các bản lỗi chạy stress ngắn hơn (20 s và 10 s cho `bug-nolock`, 10 s và 5 s cho `bug-recheck` và `bug-sleep`). Bảng ghi kết quả của lần chạy với `capacity=4096`.

| Test | đúng | bug-nolock | bug-recheck | bug-sleep |
|---|---|---|---|---|
| T01–T04, T07, T10–T12, T14–T21 | PASS | PASS | PASS | PASS |
| T05, T06, T08, T09, T13 | PASS | PASS | PASS | FAIL |
| T22 | PASS | FAIL | FAIL | FAIL |
| T23 | PASS | FAIL | FAIL | FAIL |
| S01 | PASS | FAIL | FAIL | FAIL |
| S02 | PASS | FAIL | PASS | FAIL |
| M00–M03, M05 | PASS | PASS | PASS | PASS |
| M04 (T01–T23 với `capacity=100`) | PASS (23/23) | FAIL (T22, T23) | FAIL (T22, T23) | FAIL (T05, T06, T08, T09, T13, T22, T23) |
| D01 | PASS | PASS | PASS | PASS |
| Tổng kết của `test_sbpipe` (4096) | 25 passed, 0 failed | 21 passed, 4 failed | 22 passed, 3 failed | 16 passed, 9 failed |
| Kết luận của `run_tests.sh` | `ALL TESTS PASSED` | `TESTS FAILED: 2 problem(s)` | `TESTS FAILED: 2 problem(s)` | `TESTS FAILED: 2 problem(s)` |

"2 problem(s)" của các bản lỗi nghĩa là `test_sbpipe` thoát với mã khác 0 cộng thêm M04 thất bại. Đúng như `run_tests.sh` được viết.

Số liệu lần chạy đúng (`logs/tests_final.log`):

| | dev0 | dev1 |
|---|---|---|
| S01: bản ghi đã ghi / đã đọc | 993 996 / 993 996 | 1 026 521 / 1 026 521 |
| S01: lost, dup, checksum hỏng, header sai, `read` ngắn, sai FIFO, lỗi `read`/`write` | tất cả 0 | tất cả 0 |
| S02: byte đã ghi / đã đọc | 55 904 550 / 55 904 550 | 67 779 962 / 67 779 962 |

Các số khác từ log đúng: major 248, minor 0 và 1 (T19); dung lượng đo được 4096 rồi 100 (T21); `rmmod` khi còn file mở báo `Module sbpipe is in use` với `refcnt=2` (M01, M01b); `insmod capacity=10` báo `sbpipe: capacity must be 64..1048576, got 10` (M03). `dmesg` của lần chạy gồm 5 dòng, đều của `sbpipe`: `loaded` (4096), `unloaded`, dòng từ chối `capacity=10`, `loaded` (100), `unloaded`.

`dmesg_full.log` (496 dòng, cả lần boot, 0 đến 2087 s) chứa đúng bốn lần nạp `sbpipe` với `capacity=4096`, ứng với bốn log ở trên (không còn lần chạy nào khác). Quét toàn bộ file không thấy BUG, WARNING, Oops, Call Trace, cảnh báo lockdep, `sleeping function called` hay hung task. Dòng duy nhất khớp chữ "warning" là thông báo của `systemd` lúc boot về IP firewall. Hai dòng `kworker/dying (...) used greatest stack depth` (trong lúc chạy `bug-sleep`) là thông báo thống kê của kernel, không phải lỗi.

## 6. Kiểm thử đột biến

Mục đích là chứng minh các test thực sự phát hiện được lỗi đồng bộ, chứ không đạt chỉ vì chúng quá dễ.

### 6.1. `bug-nolock`: bỏ lock khỏi đường dữ liệu

`sb_lock()` và `sb_unlock()` thành hàm rỗng, nên `read` và `write` sửa `head` và `count` mà không có lock. Thêm `sb_race_window()` (một `udelay(3)`) giữa lúc tính `n` và lúc cập nhật để hai CPU dễ chen vào nhau hơn.

Kết quả (`logs/tests_nolock.log`): T01–T21 vẫn đạt vì chúng chỉ có một hoặc hai luồng, không tranh chấp thật sự. Bốn test thất bại là T22, T23, S01, S02:

| | |
|---|---|
| T22 (`capacity=4096`) | vòng 9: 6 reader cùng trả về sau một lần ghi 1 byte, lẽ ra chỉ 1 |
| T22 (`capacity=100`) | vòng 6: 2 reader trả về |
| S01 dev0: bản ghi đã ghi | 498 700 |
| S01 dev0: bản ghi đọc nguyên vẹn | 74 600 |
| mất (`lost`) / trùng (`dup`) | 487 731 / 63 631 |
| sai checksum | 4 341 021 |
| sai thứ tự FIFO | 3 648 |
| reader treo, không bao giờ thấy EOF | cả 4 |
| S02 | `dev0 reader HUNG` |

T23 thất bại ngay ở "round 0: fill to capacity", tức là thất bại dây chuyền: test trước (T22) đã để thiết bị ở trạng thái hỏng (`WARNING: /dev/sbpipe0 never became empty`). Vì vậy T22, S01 và S02 mới là bằng chứng phát hiện lỗi trực tiếp. Trong log chỉ có dòng của dev0 cho S01: sau đó S01 bị `alarm()` kill (`killed by signal 14`) khi còn chờ reader của dev1.

Số bản ghi sai checksum (4,34 triệu) lớn hơn nhiều số bản ghi đã ghi (498 700) vì mỗi lần reader đọc ra dữ liệu rác đều được tính một lần, và reader không bao giờ dừng. Điều này phù hợp với việc hai tiến trình cùng đọc rồi cùng trừ `count`: nếu `count` nhỏ hơn tổng hai lần trừ, giá trị `size_t` quấn xuống một số rất lớn, reader luôn thấy buffer "còn dữ liệu" và đọc ra rác. Hai writer cùng tính một vị trí ghi thì ghi đè nhau, gây mất dữ liệu. Giá trị `count` chưa được đo trực tiếp nên đây là suy luận từ mã và số liệu, không phải quan sát trực tiếp; dấu hiệu quan sát được (mất, trùng, hỏng, FIFO sai, reader không dừng) đều nhất quán với việc không có lock.

`dmesg` vẫn sạch (D01 đạt). Mọi chỉ số vào ring đều bị chặn bằng `% cap` và `min(...)` nên lỗi chỉ làm sai dữ liệu, không ghi ra ngoài buffer. D01 vì thế không bắt được lỗi này; S01, S02 và T22 mới là các test làm việc đó.

### 6.2. `bug-recheck`: không kiểm tra lại điều kiện sau khi thức

`while (d->count == 0)` trong `sbpipe_read` và `while (d->cap - d->count < need)` trong `sbpipe_write` đổi thành `if` (macro `SB_RECHECK`). Một lần `wake_up` đánh thức mọi tiến trình đang chờ; chỉ một tiến trình lấy được dữ liệu hoặc chỗ trống, các tiến trình còn lại phải ngủ lại. Ở bản lỗi chúng đi thẳng vào đọc/ghi.

Kết quả (`logs/tests_recheck.log`): T22, T23, S01 thất bại, S02 vẫn đạt.

- T22 vòng 8: 3 reader trả về sau một lần ghi 1 byte (`capacity=100`: vòng 1: 2 reader).
- T23 vòng 0: `writer 0 wrote 0 instead of 20` (`capacity=100`: `writer wrote 0`). Một writer thức dậy khi chỗ trống đã bị tiến trình khác lấy mất, nên `min(len, cap - count)` bằng 0.
- S01: dev0 mất 7 bản ghi (`bad_checksum=7`, `short_reads=2`), dev1 mất 102 (`bad_checksum=102`, `short_reads=2`), mỗi thiết bị có `wr_err=3`, tức ba lần `write` trả số byte khác 61. Một writer thức dậy với ít chỗ hơn dự tính ghi một phần bản ghi, làm hỏng tính nguyên tử và làm lệch ranh giới bản ghi của reader. Đây là suy luận từ mã và các bộ đếm.

`dmesg` sạch.

### 6.3. `bug-sleep`: ngủ khi đang giữ lock

`sb_wait_readable()` và `sb_wait_writable()` gọi `wait_event_interruptible()` mà không nhả mutex trước. Reader đang ngủ vì buffer rỗng vẫn giữ lock, nên writer không bao giờ lấy được lock để ghi và đánh thức nó. Ngược lại writer đang ngủ vì buffer đầy cũng giữ lock và chặn reader.

Kết quả (`logs/tests_sleep.log`, lần này chạy hết và in đủ `SUMMARY: 16 passed, 9 failed`): T05, T06, T08, T09, T13, T22, T23, S01, S02 thất bại. Các test T bị `alarm()` kill (`killed by signal 14`). S01: cả 4 writer của dev0 `HUNG`, `wrote=0 read=0`. S02: `dev0 writer HUNG`. Với `capacity=100` có 7 test T thất bại nên M04 thất bại theo.

Các test vẫn đạt đáng chú ý: T11, T12 (signal đánh thức tiến trình đang ngủ, hàm nhả lock trên đường `-ERESTARTSYS`); T17 (`poll` không lấy lock nên không bị tiến trình đang ngủ chặn); T07, T10 (chỉ đi đường non-blocking, không bao giờ ngủ).

`dmesg` vẫn sạch (D01 đạt) vì ngủ khi giữ mutex là hợp lệ với kernel (khác spinlock), nên `DEBUG_ATOMIC_SLEEP` cũng không phàn nàn. Đây là lỗi logic (deadlock), chỉ lộ ra khi test thật sự làm hai phía đánh thức nhau. Cả lần chạy mất khoảng 16 phút vì mỗi test treo phải chờ hết `alarm()`.

## 7. Giới hạn của bộ test

- D01 chưa từng được chứng minh bắt được lỗi: ở cả ba bản lỗi `dmesg` đều sạch. Với driver này, "không ngủ khi giữ spinlock" đúng vì driver không dùng spinlock nào; nếu có thì D01 mới có ý nghĩa.
- Chưa có test cho broken pipe vì driver không xử lý trường hợp này (xem `README.md`).
- Các test có ngủ dùng ngưỡng 300 ms và 2 s, dựa trên đồng hồ thật, nên có thể không ổn định trên máy quá chậm hoặc quá tải.
- T22 và T23 phụ thuộc vào thời điểm: cửa sổ race của ý "kiểm tra lại điều kiện" rất hẹp nên test lặp 60 vòng; xác suất phát hiện cao nhưng không phải 100% trong một lần chạy.
- Chạy thật chỉ trên kernel 5.15.163. Trên kernel 6.8 mới chỉ biên dịch thử (không nạp).
