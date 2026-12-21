# sbpipe - biên dịch trên HOST (Kbuild, kernel 5.15.163), chạy trên guest QEMU.
ifneq ($(KERNELRELEASE),)
obj-m := sbpipe.o
ccflags-y += -Wall -Wno-unused-parameter $(SBPIPE_DEFS)
else
KDIR      ?= $(HOME)/linux-5.15.163
GUEST     ?= student@127.0.0.1
PORT      ?= 2222
RDIR      ?= sbpipe
STRESS_SECS ?= 60
BULK_SECS   ?= 15
LOGTAG      ?= final
CC        ?= gcc
SSH       = ssh -tt -p $(PORT) $(GUEST)
SCP       = scp -P $(PORT)

.PHONY: all test unload clean clean-ko logs bug-nolock bug-sleep bug-recheck push

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

test_sbpipe: test_sbpipe.c
	$(CC) -Wall -Wextra -O2 -pthread -static $< -o $@

# chép module + chương trình test sang guest
push: all test_sbpipe
	ssh -p $(PORT) $(GUEST) 'mkdir -p ~/$(RDIR)'
	$(SCP) sbpipe.ko test_sbpipe run_tests.sh $(GUEST):$(RDIR)/

# một script trong guest: nạp module, chạy mọi test, kiểm tra rmmod và dmesg
test: push
	$(SSH) 'cd ~/$(RDIR) && chmod +x run_tests.sh && sudo LOGTAG=$(LOGTAG) STRESS_SECS=$(STRESS_SECS) BULK_SECS=$(BULK_SECS) ./run_tests.sh'

unload:
	$(SSH) 'sudo rmmod sbpipe'

# lấy tests.log / dmesg.log sinh ra trong guest về host (phụ lục báo cáo)
logs:
	mkdir -p logs
	$(SCP) '$(GUEST):$(RDIR)/logs/*' logs/

# ---- driver cố ý gây lỗi: bộ test BẮT BUỘC phải FAIL trên các bản này ----
bug-nolock:
	$(MAKE) clean-ko
	$(MAKE) all SBPIPE_DEFS=-DSBPIPE_BUG_NOLOCK
	-$(MAKE) test STRESS_SECS=20 BULK_SECS=10 LOGTAG=nolock SBPIPE_DEFS=-DSBPIPE_BUG_NOLOCK
	$(MAKE) clean-ko

bug-sleep:
	$(MAKE) clean-ko
	$(MAKE) all SBPIPE_DEFS=-DSBPIPE_BUG_SLEEP_LOCKED
	-$(MAKE) test STRESS_SECS=10 BULK_SECS=5 LOGTAG=sleep SBPIPE_DEFS=-DSBPIPE_BUG_SLEEP_LOCKED
	$(MAKE) clean-ko

bug-recheck:
	$(MAKE) clean-ko
	$(MAKE) all SBPIPE_DEFS=-DSBPIPE_BUG_NORECHECK
	-$(MAKE) test STRESS_SECS=10 BULK_SECS=5 LOGTAG=recheck SBPIPE_DEFS=-DSBPIPE_BUG_NORECHECK
	$(MAKE) clean-ko

clean-ko:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

clean: clean-ko
	rm -f test_sbpipe
endif
