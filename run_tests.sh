#!/bin/bash
# run_tests.sh - script DUY NHẤT chạy toàn bộ bộ test sbpipe.
# Chạy trong guest, bằng root, từ thư mục chứa sbpipe.ko và test_sbpipe:
#       sudo STRESS_SECS=60 ./run_tests.sh
# Mã thoát 0 chỉ khi mọi test đạt và dmesg sạch.
#
# Biến môi trường: STRESS_SECS (mặc định 60)  BULK_SECS (mặc định 15)  LOGTAG (hậu tố tên file log)

cd "$(dirname "$0")" || exit 2
STRESS_SECS=${STRESS_SECS:-60}
BULK_SECS=${BULK_SECS:-15}
TAG=${LOGTAG:-final}
mkdir -p logs
LOG=logs/tests_$TAG.log
DMLOG=logs/dmesg_$TAG.log
exec > >(tee "$LOG") 2>&1

fails=0
pass() { echo "[PASS] $1  $2"; }
fail() { echo "[FAIL] $1  $2"; fails=$((fails + 1)); }

if [ "$(id -u)" -ne 0 ]; then echo "run as root (sudo)"; exit 2; fi
[ -f sbpipe.ko ] && [ -x test_sbpipe ] || { echo "sbpipe.ko / test_sbpipe missing"; exit 2; }

mod_gone() {	# module không được để lại bất kỳ dấu vết nào
	! lsmod | grep -q '^sbpipe ' && ! grep -qw sbpipe /proc/devices &&
	[ ! -e /sys/class/sbpipe ] && [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ] &&
	[ ! -e /sys/module/sbpipe ]
}

echo "=== platform ==="
echo "date   : $(date -Is)"
echo "kernel : $(uname -r)"
echo "cpus   : $(nproc)"
echo "memory : $(free -m | awk '/Mem:/{print $2" MB"}')"
if [ "$(nproc)" -lt 2 ]; then
	echo "[FAIL] ENV  need >= 2 CPUs (race conditions are not reproducible on one CPU)"
	exit 2
fi

# ---------------------------------------------------------------- bắt đầu --
lsmod | grep -q '^sbpipe ' && rmmod sbpipe
sleep 0.5
BASE=$(dmesg | wc -l)			# mọi dòng dmesg sau mốc này thuộc về lần chạy test

echo; echo "=== load module (capacity=4096) ==="
if insmod ./sbpipe.ko; then pass M00 "insmod sbpipe.ko"; else fail M00 "insmod failed"; exit 1; fi
for i in 1 2 3 4 5 6 7 8 9 10; do [ -c /dev/sbpipe1 ] && break; sleep 0.3; done
chmod 666 /dev/sbpipe0 /dev/sbpipe1
ls -l /dev/sbpipe0 /dev/sbpipe1
grep sbpipe /proc/devices
cat /sys/module/sbpipe/parameters/capacity

echo; echo "=== C test-suite (default capacity) ==="
STRESS_SECS=$STRESS_SECS BULK_SECS=$BULK_SECS \
	timeout -s KILL $((STRESS_SECS + BULK_SECS + 1200)) ./test_sbpipe
rc=$?
[ $rc -eq 0 ] || { echo "test_sbpipe exit status $rc"; fails=$((fails + 1)); }

# ------------------------------------------------------ hành vi của rmmod --
echo; echo "=== module life-cycle ==="
exec 3<>/dev/sbpipe0
if rmmod sbpipe 2>/tmp/rmmod.err; then
	fail M01 "rmmod succeeded while /dev/sbpipe0 was open"
else
	pass M01 "rmmod refused while a file is open: $(tr -d '\n' </tmp/rmmod.err)"
fi
refcnt=$(cat /sys/module/sbpipe/refcnt 2>/dev/null)
[ "${refcnt:-0}" -ge 1 ] && pass M01b "refcnt=$refcnt while open" || fail M01b "refcnt=$refcnt"
exec 3>&-
sleep 0.2
if rmmod sbpipe; then
	if mod_gone; then pass M02 "rmmod after close: module, nodes, class and major all gone"
	else fail M02 "something left behind after rmmod"; fi
else
	fail M02 "rmmod failed after all files were closed"
fi

# tham số không hợp lệ phải bị từ chối gọn gàng, không để lại gì
if insmod ./sbpipe.ko capacity=10 2>/dev/null; then
	fail M03 "insmod capacity=10 should have been rejected"; rmmod sbpipe
else
	mod_gone && pass M03 "capacity=10 rejected, nothing left behind" || fail M03 "leftovers after failed insmod"
fi

# chạy lại các test hành vi với capacity nhỏ và lẻ
echo; echo "=== C test-suite again with capacity=100 (stress tests skipped) ==="
if insmod ./sbpipe.ko capacity=100; then
	for i in 1 2 3 4 5 6 7 8 9 10; do [ -c /dev/sbpipe1 ] && break; sleep 0.3; done
	chmod 666 /dev/sbpipe0 /dev/sbpipe1
	T=$(printf 'T%02d ' $(seq 1 23))
	timeout -s KILL 900 ./test_sbpipe $T
	[ $? -eq 0 ] && pass M04 "all behaviour tests pass with capacity=100" || fail M04 "behaviour tests failed with capacity=100"
	rmmod sbpipe && mod_gone && pass M05 "final rmmod, nothing left" || fail M05 "final rmmod"
else
	fail M04 "insmod capacity=100 failed"
fi

# ---------------------------------------------------------------- dmesg --
echo; echo "=== dmesg check ==="
dmesg | tail -n +$((BASE + 1)) > "$DMLOG"
cat "$DMLOG"
PATTERN='BUG:|kernel BUG|WARNING:|Oops|Call Trace:|general protection fault|possible circular locking|possible recursive locking|inconsistent lock state|sleeping function called|BUG: scheduling while atomic|RIP: 0010|BUG: unable to handle|INFO: task .* blocked|blocked for more than|soft lockup|hard LOCKUP|rcu: INFO|list_add corruption|list_del corruption|refcount_t:|UBSAN|KASAN'
if grep -E "$PATTERN" "$DMLOG"; then
	fail D01 "dmesg contains oops/BUG/WARNING (lines above)"
else
	pass D01 "dmesg clean: no oops, BUG or WARNING during the test run"
fi

echo
[ -n "$SUDO_USER" ] && chown -R "$SUDO_USER" logs 2>/dev/null
if [ "$fails" -eq 0 ]; then echo "ALL TESTS PASSED"; exit 0; fi
echo "TESTS FAILED: $fails problem(s)"
exit 1
