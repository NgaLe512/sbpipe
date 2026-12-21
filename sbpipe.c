// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - character device kiểu pipe, phát triển từ simplebuf.
 *
 * SBPIPE_BUG (chỉ dùng để chứng minh bộ test phát hiện được lỗi):
 *   0: driver đúng
 *   1: ngủ trong khi vẫn giữ mutex
 *   2: bỏ lock khi sao chép dữ liệu ra ở read()
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/delay.h>
#include <linux/version.h>

#ifndef SBPIPE_BUG
#define SBPIPE_BUG 0
#endif

#define SB_NDEV   2
#define SB_ATOMIC 64			/* write() <= 64 byte là nguyên tử */
#define SB_MAXCAP (16U << 20)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "dung lượng ring buffer mỗi thiết bị (byte)");

struct sbpipe_dev {
	char *buf;			/* capacity byte */
	size_t head;			/* vị trí byte cũ nhất */
	size_t count;			/* số byte hợp lệ */
	unsigned int nwriters;		/* số struct file mở để ghi */
	struct mutex lock;		/* bảo vệ buf, head, count, nwriters */
	wait_queue_head_t readq;	/* reader chờ dữ liệu */
	wait_queue_head_t writeq;	/* writer chờ chỗ trống */
	struct cdev cdev;
};

static struct sbpipe_dev sb_devs[SB_NDEV];
static dev_t sb_devt;
static struct class *sb_class;

/*
 * Nhả lock, ngủ đến khi cond đúng, rồi lấy lại lock.
 * Trả về 0 (đang giữ lock) hoặc -ERESTARTSYS (không giữ lock).
 */
#if SBPIPE_BUG == 1
#define sb_sleep(d, wq, cond)						\
({									\
	int __r = wait_event_interruptible(wq, cond);			\
	if (__r)							\
		mutex_unlock(&(d)->lock);				\
	__r;								\
})
#else
#define sb_sleep(d, wq, cond)						\
({									\
	int __r;							\
	mutex_unlock(&(d)->lock);					\
	__r = wait_event_interruptible(wq, cond);			\
	if (!__r && mutex_lock_interruptible(&(d)->lock))		\
		__r = -ERESTARTSYS;					\
	__r;								\
})
#endif

static ssize_t sbpipe_read(struct file *file, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t n, first, head;
	int ret;

	if (!len)
		return 0;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	/* Luôn kiểm tra lại điều kiện sau khi thức và đã giữ lock. */
	while (!d->count) {
		if (!d->nwriters) {
			mutex_unlock(&d->lock);
			return 0;	/* EOF */
		}
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&d->lock);
			return -EAGAIN;
		}
		ret = sb_sleep(d, d->readq,
			       READ_ONCE(d->count) || !READ_ONCE(d->nwriters));
		if (ret)
			return -ERESTARTSYS;
	}

	n = min(len, d->count);
	head = d->head;
	first = min_t(size_t, n, capacity - head);

#if SBPIPE_BUG == 2
	mutex_unlock(&d->lock);
	usleep_range(50, 100);		/* nới rộng cửa sổ race */
#endif
	/* Chỉ cập nhật head/count khi cả hai đoạn đều sao chép thành công. */
	if (copy_to_user(ubuf, d->buf + head, first) ||
	    copy_to_user(ubuf + first, d->buf, n - first)) {
#if SBPIPE_BUG != 2
		mutex_unlock(&d->lock);
#endif
		return -EFAULT;
	}
#if SBPIPE_BUG == 2
	mutex_lock(&d->lock);
	d->head = (d->head + min(n, d->count)) % capacity;
	d->count -= min(n, d->count);
#else
	d->head = (head + n) % capacity;
	d->count -= n;
#endif
	mutex_unlock(&d->lock);

	wake_up_interruptible(&d->writeq);
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t need, n, tail, first;
	int ret;

	if (!len)
		return 0;
	/* Ghi nhỏ cần đủ chỗ cho cả khối; ghi lớn chỉ cần 1 byte trống. */
	need = len <= SB_ATOMIC ? len : 1;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	while (capacity - d->count < need) {
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&d->lock);
			return -EAGAIN;
		}
		ret = sb_sleep(d, d->writeq,
			       capacity - READ_ONCE(d->count) >= need);
		if (ret)
			return -ERESTARTSYS;
	}

	n = min_t(size_t, len, capacity - d->count);
	tail = (d->head + d->count) % capacity;
	first = min_t(size_t, n, capacity - tail);

	/* Ghi vào vùng trống; byte chưa "commit" thì reader không thấy. */
	if (copy_from_user(d->buf + tail, ubuf, first) ||
	    copy_from_user(d->buf, ubuf + first, n - first)) {
		mutex_unlock(&d->lock);
		return -EFAULT;
	}
	d->count += n;
	mutex_unlock(&d->lock);

	wake_up_interruptible(&d->readq);
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *d = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &d->readq, wait);
	poll_wait(file, &d->writeq, wait);

	mutex_lock(&d->lock);
	if (d->count)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (!d->nwriters)
		mask |= EPOLLHUP;	/* read() sẽ trả EOF, đừng để poll treo */
	if (d->count < capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&d->lock);
	return mask;
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = container_of(inode->i_cdev,
					    struct sbpipe_dev, cdev);

	file->private_data = d;
	if (file->f_mode & FMODE_WRITE) {
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		d->nwriters++;
		mutex_unlock(&d->lock);
	}
	return stream_open(inode, file);	/* lseek/pread -> ESPIPE */
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = file->private_data;
	bool last = false;

	if (file->f_mode & FMODE_WRITE) {
		mutex_lock(&d->lock);
		last = --d->nwriters == 0;
		mutex_unlock(&d->lock);
	}
	if (last)			/* đánh thức reader để nhận EOF */
		wake_up_interruptible(&d->readq);
	return 0;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,		/* chặn rmmod khi còn file mở */
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_add(int i)
{
	struct sbpipe_dev *d = &sb_devs[i];
	dev_t devt = MKDEV(MAJOR(sb_devt), i);
	struct device *dev;
	int ret;

	mutex_init(&d->lock);
	init_waitqueue_head(&d->readq);
	init_waitqueue_head(&d->writeq);
	d->buf = kvmalloc(capacity, GFP_KERNEL);
	if (!d->buf)
		return -ENOMEM;

	cdev_init(&d->cdev, &sbpipe_fops);
	d->cdev.owner = THIS_MODULE;
	ret = cdev_add(&d->cdev, devt, 1);	/* thiết bị "sống" từ đây */
	if (ret)
		goto err_buf;

	dev = device_create(sb_class, NULL, devt, NULL, "sbpipe%d", i);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_cdev;
	}
	return 0;

err_cdev:
	cdev_del(&d->cdev);
err_buf:
	kvfree(d->buf);
	return ret;
}

static void sbpipe_del(int i)
{
	device_destroy(sb_class, MKDEV(MAJOR(sb_devt), i));
	cdev_del(&sb_devs[i].cdev);
	kvfree(sb_devs[i].buf);
}

static int __init sbpipe_init(void)
{
	int i, ret;

	if (capacity < SB_ATOMIC || capacity > SB_MAXCAP) {
		pr_err("sbpipe: capacity phải thuộc [%d, %u]\n",
		       SB_ATOMIC, SB_MAXCAP);
		return -EINVAL;
	}
	ret = alloc_chrdev_region(&sb_devt, 0, SB_NDEV, "sbpipe");
	if (ret)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sb_class = class_create("sbpipe");
#else
	sb_class = class_create(THIS_MODULE, "sbpipe");
#endif
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_region;
	}
	for (i = 0; i < SB_NDEV; i++) {
		ret = sbpipe_add(i);
		if (ret)
			goto err_devs;
	}
	pr_info("sbpipe: major %d, capacity %u\n", MAJOR(sb_devt), capacity);
	return 0;

err_devs:
	while (--i >= 0)
		sbpipe_del(i);
	class_destroy(sb_class);
err_region:
	unregister_chrdev_region(sb_devt, SB_NDEV);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = 0; i < SB_NDEV; i++)
		sbpipe_del(i);
	class_destroy(sb_class);
	unregister_chrdev_region(sb_devt, SB_NDEV);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe: pipe-like character device");
