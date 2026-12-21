// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - character device hoạt động như đường ống (pipe), phát triển từ
 * simplebuf.c (ELT3297).
 *
 *   /dev/sbpipe0, /dev/sbpipe1   (major cấp động, cdev + class + device)
 *
 * Mỗi thiết bị sở hữu riêng: một ring buffer `capacity` byte, MỘT mutex và HAI
 * wait queue (rq: reader chờ dữ liệu / EOF, wq: writer chờ chỗ trống).
 *
 * Các bất biến của ring buffer (đều do dev->lock bảo vệ):
 *   I1  0 <= count <= cap
 *   I2  0 <= head  <  cap
 *   I3  các byte hợp lệ là buf[(head + i) % cap], 0 <= i < count (cũ nhất trước)
 *   I4  nwriters == số file đang mở có quyền ghi (FMODE_WRITE)
 *
 * Vì sao dùng mutex mà không dùng spinlock: read()/write() gọi copy_to_user() /
 * copy_from_user() khi đang giữ lock, mà hai hàm này có thể gặp page fault và
 * ngủ. Không bao giờ được giữ spinlock qua một lần ngủ.
 *
 * Quy tắc ngủ: tiến trình không bao giờ ngủ khi đang giữ dev->lock. Trình tự:
 *      lock -> kiểm tra điều kiện -> (sai) unlock -> wait_event() -> lock -> kiểm tra lại
 * wait_event() kiểm tra lại điều kiện sau khi đã xếp mình vào hàng đợi, còn phía
 * đánh thức luôn đổi trạng thái TRƯỚC khi gọi wake_up(), nên không thể mất
 * lần đánh thức nào.
 *
 * Các bản biên dịch cố ý gây lỗi (để chứng minh bộ test bắt được lỗi thật):
 *   -DSBPIPE_BUG_NOLOCK        đường dữ liệu không lấy lock (kèm cửa sổ race)
 *   -DSBPIPE_BUG_SLEEP_LOCKED  reader/writer ngủ khi vẫn đang giữ lock
 *   -DSBPIPE_BUG_NORECHECK     không kiểm tra lại điều kiện sau khi thức (while -> if)
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/delay.h>
#include <linux/version.h>

#define DEVICE_NAME	"sbpipe"
#define NDEVS		2
#define ATOMIC_MAX	64		/* write <= 64 byte: ghi trọn gói hoặc không ghi gì */
#define CAPACITY_MAX	(1U << 20)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "ring buffer size per device in bytes (64..1048576, default 4096)");

struct sbpipe_dev {
	struct cdev		cdev;
	dev_t			devt;
	struct mutex		lock;		/* bảo vệ mọi trường bên dưới */
	wait_queue_head_t	rq;		/* reader: chờ có dữ liệu hoặc hết writer */
	wait_queue_head_t	wq;		/* writer: chờ có chỗ trống */
	u8			*buf;
	size_t			cap;
	size_t			head;		/* chỉ số của byte cũ nhất */
	size_t			count;		/* số byte hợp lệ đang chứa */
	unsigned int		nwriters;	/* số file đang mở có quyền ghi */
};

static struct sbpipe_dev sb_devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;

/* Vòng kiểm tra lại điều kiện sau khi thức. Bản lỗi cố ý (-DSBPIPE_BUG_NORECHECK)
 * chỉ kiểm tra một lần: tin rằng thức dậy nghĩa là điều kiện đã đúng. */
#ifdef SBPIPE_BUG_NORECHECK
#define SB_RECHECK if
#else
#define SB_RECHECK while
#endif

/* ---- hàm bọc lock (chỉ cho đường dữ liệu; open/release luôn lấy lock) ---- */
#ifdef SBPIPE_BUG_NOLOCK
static inline int  sb_lock(struct sbpipe_dev *d)   { return 0; }
static inline void sb_unlock(struct sbpipe_dev *d) { }
static inline void sb_race_window(void)            { udelay(3); }
#else
static inline int  sb_lock(struct sbpipe_dev *d)   { return mutex_lock_interruptible(&d->lock); }
static inline void sb_unlock(struct sbpipe_dev *d) { mutex_unlock(&d->lock); }
static inline void sb_race_window(void)            { }
#endif

/*
 * Ngủ cho đến khi điều kiện thỏa. Quy ước: gọi khi đang giữ d->lock.
 * Trả 0 và đã giữ lại lock, hoặc -ERESTARTSYS và lock đã được NHẢ.
 */
#ifdef SBPIPE_BUG_SLEEP_LOCKED
/* LỖI (cố ý): ngủ khi vẫn giữ lock - phía đánh thức không bao giờ chạy được */
static int sb_wait_readable(struct sbpipe_dev *d)
{
	if (wait_event_interruptible(d->rq,
			READ_ONCE(d->count) > 0 || READ_ONCE(d->nwriters) == 0)) {
		sb_unlock(d);
		return -ERESTARTSYS;
	}
	return 0;
}

static int sb_wait_writable(struct sbpipe_dev *d, size_t need)
{
	if (wait_event_interruptible(d->wq,
			READ_ONCE(d->cap) - READ_ONCE(d->count) >= need)) {
		sb_unlock(d);
		return -ERESTARTSYS;
	}
	return 0;
}
#else
static int sb_wait_readable(struct sbpipe_dev *d)
{
	sb_unlock(d);				/* không bao giờ ngủ khi đang giữ lock */
	if (wait_event_interruptible(d->rq,
			READ_ONCE(d->count) > 0 || READ_ONCE(d->nwriters) == 0))
		return -ERESTARTSYS;		/* bị signal ngắt */
	if (sb_lock(d))
		return -ERESTARTSYS;
	return 0;				/* nơi gọi sẽ kiểm tra lại điều kiện */
}

static int sb_wait_writable(struct sbpipe_dev *d, size_t need)
{
	sb_unlock(d);
	if (wait_event_interruptible(d->wq,
			READ_ONCE(d->cap) - READ_ONCE(d->count) >= need))
		return -ERESTARTSYS;
	if (sb_lock(d))
		return -ERESTARTSYS;
	return 0;
}
#endif

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	stream_open(inode, file);		/* không cho định vị: lseek() -> -ESPIPE */
	file->private_data = d;

	mutex_lock(&d->lock);
	if (file->f_mode & FMODE_WRITE)
		WRITE_ONCE(d->nwriters, d->nwriters + 1);
	mutex_unlock(&d->lock);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = file->private_data;
	bool last = false;

	mutex_lock(&d->lock);
	if (file->f_mode & FMODE_WRITE) {
		WRITE_ONCE(d->nwriters, d->nwriters - 1);
		last = (d->nwriters == 0);
	}
	mutex_unlock(&d->lock);

	if (last)				/* reader phải thấy EOF ngay */
		wake_up_interruptible(&d->rq);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t n, first;
	ssize_t ret;

	if (len == 0)
		return 0;
	if (sb_lock(d))
		return -ERESTARTSYS;

	SB_RECHECK (d->count == 0) {
		if (d->nwriters == 0) {			/* hết file (EOF) */
			ret = 0;
			goto out;
		}
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		ret = sb_wait_readable(d);		/* đã nhả lock trong lúc ngủ */
		if (ret)
			return ret;			/* lock đã được nhả */
	}

	n = min(len, d->count);
	first = min(n, d->cap - d->head);
	sb_race_window();
	/* chép trước, cập nhật sau: khi -EFAULT thì chưa có byte nào bị lấy đi */
	if (copy_to_user(ubuf, d->buf + d->head, first) ||
	    (n > first && copy_to_user(ubuf + first, d->buf, n - first))) {
		ret = -EFAULT;
		goto out;
	}
	d->head = (d->head + n) % d->cap;
	WRITE_ONCE(d->count, d->count - n);
	ret = n;
out:
	sb_unlock(d);
	if (ret > 0)
		wake_up_interruptible(&d->wq);		/* vừa giải phóng được chỗ trống */
	return ret;
}

static ssize_t sbpipe_write(struct file *file, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t need, n, tail, first;
	ssize_t ret;

	if (len == 0)
		return 0;
	/* <= 64 byte: trọn gói hoặc không, nên phải chờ đủ len byte trống.
	 * >  64 byte: ghi được bao nhiêu thì ghi, nên chỉ cần 1 byte trống. */
	need = len <= ATOMIC_MAX ? len : 1;

	if (sb_lock(d))
		return -ERESTARTSYS;

	SB_RECHECK (d->cap - d->count < need) {
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		ret = sb_wait_writable(d, need);
		if (ret)
			return ret;
	}

	n = min(len, d->cap - d->count);
	tail = (d->head + d->count) % d->cap;
	first = min(n, d->cap - tail);
	sb_race_window();
	/* chép vào vùng TRỐNG trước, tăng count sau: -EFAULT không làm đổi
	 * nội dung có thể đọc được */
	if (copy_from_user(d->buf + tail, ubuf, first) ||
	    (n > first && copy_from_user(d->buf, ubuf + first, n - first))) {
		ret = -EFAULT;
		goto out;
	}
	WRITE_ONCE(d->count, d->count + n);
	ret = n;
out:
	sb_unlock(d);
	if (ret > 0)
		wake_up_interruptible(&d->rq);		/* đã có dữ liệu mới */
	return ret;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *d = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &d->rq, wait);
	poll_wait(file, &d->wq, wait);

	/* Đọc không cần lock: poll không bao giờ được bị chặn bởi lock dữ liệu.
	 * Các biến đọc bằng READ_ONCE và nơi gọi vẫn kiểm tra lại sau đó.
	 * Hết writer thì read() sẽ trả 0 ngay, nên coi là "đọc được" (EOF):
	 * báo EPOLLIN | EPOLLRDNORM cùng EPOLLHUP, giống pipe. */
	if (file->f_mode & FMODE_READ) {
		if (READ_ONCE(d->count) > 0 || READ_ONCE(d->nwriters) == 0)
			mask |= EPOLLIN | EPOLLRDNORM;
		if (READ_ONCE(d->nwriters) == 0)
			mask |= EPOLLHUP;
	}
	if (file->f_mode & FMODE_WRITE) {
		if (d->cap - READ_ONCE(d->count) > 0)
			mask |= EPOLLOUT | EPOLLWRNORM;
	}
	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,	/* file đang mở giữ module: rmmod bị từ chối */
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
	/* không có .llseek: stream_open() xóa FMODE_LSEEK, lseek() -> -ESPIPE */
};

static int __init sbpipe_init(void)
{
	struct device *dev;
	int ret, i;

	if (capacity < ATOMIC_MAX || capacity > CAPACITY_MAX) {
		pr_err("sbpipe: capacity must be %d..%u, got %u\n",
		       ATOMIC_MAX, CAPACITY_MAX, capacity);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, DEVICE_NAME);
	if (ret)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sb_class = class_create(DEVICE_NAME);
#else
	sb_class = class_create(THIS_MODULE, DEVICE_NAME);
#endif
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_region;
	}

	for (i = 0; i < NDEVS; i++) {
		struct sbpipe_dev *d = &sb_devs[i];

		d->devt = MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
		d->cap = capacity;
		d->head = 0;
		d->count = 0;
		d->nwriters = 0;
		mutex_init(&d->lock);
		init_waitqueue_head(&d->rq);
		init_waitqueue_head(&d->wq);
		d->buf = kvzalloc(capacity, GFP_KERNEL);
		if (!d->buf) {
			ret = -ENOMEM;
			goto err_devices;
		}

		cdev_init(&d->cdev, &sbpipe_fops);
		d->cdev.owner = THIS_MODULE;	/* phải đặt sau cdev_init() vì nó xóa trắng cdev */
		ret = cdev_add(&d->cdev, d->devt, 1);	/* từ đây thiết bị đã hoạt động */
		if (ret) {
			kvfree(d->buf);
			goto err_devices;
		}

		dev = device_create(sb_class, NULL, d->devt, NULL,
				    DEVICE_NAME "%d", i);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			cdev_del(&d->cdev);
			kvfree(d->buf);
			goto err_devices;
		}
	}

	pr_info("sbpipe: loaded, %d devices, major %u, capacity %u\n",
		NDEVS, MAJOR(base_dev), capacity);
	return 0;

err_devices:
	while (--i >= 0) {			/* gỡ ngược: cái tạo sau gỡ trước */
		device_destroy(sb_class, sb_devs[i].devt);
		cdev_del(&sb_devs[i].cdev);
		kvfree(sb_devs[i].buf);
	}
	class_destroy(sb_class);
err_region:
	unregister_chrdev_region(base_dev, NDEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = NDEVS - 1; i >= 0; i--) {
		device_destroy(sb_class, sb_devs[i].devt);
		cdev_del(&sb_devs[i].cdev);
		kvfree(sb_devs[i].buf);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tran Huy Hoang");
MODULE_DESCRIPTION("sbpipe: pipe-like character device (ELT3297 final project)");
