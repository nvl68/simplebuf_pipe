// SPDX-License-Identifier: GPL-2.0
/* ELT3297: sbpipe - pipe-like character device developed from simplebuf.c */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
/* INTENTIONALLY BUGGY: mutex disabled for negative concurrency test. */
#undef mutex_lock
#define mutex_lock(m) do { (void)(m); } while (0)
#undef mutex_lock_interruptible
#define mutex_lock_interruptible(m) ({ (void)(m); 0; })
#undef mutex_unlock
#define mutex_unlock(m) do { (void)(m); } while (0)
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/version.h>

#define NDEVS			2
#define DEFAULT_CAPACITY	4096U
#define ATOMIC_WRITE_MAX	64U

static unsigned int capacity = DEFAULT_CAPACITY;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "ring buffer capacity in bytes (default 4096)");

/*
 * Per-device state (independent between /dev/sbpipe0 and /dev/sbpipe1).
 * Invariants under lock: 0 <= count <= cap, 0 <= head, tail < cap,
 * head == (tail + count) % cap.
 */
struct sbpipe_dev {
	char			*buf;
	size_t			cap;
	size_t			head;
	size_t			tail;
	size_t			count;
	unsigned int		writers;
	struct mutex		lock;
	wait_queue_head_t	read_wq;
	wait_queue_head_t	write_wq;
	struct cdev		cdev;
};

static struct sbpipe_dev devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;

static dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev =
		container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	int ret;

	ret = stream_open(inode, file);
	if (ret)
		return ret;

	file->private_data = dev;

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);
	mutex_unlock(&dev->lock);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;
	bool last_writer = false;

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_WRITE) {
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			last_writer = true;
	}
	mutex_unlock(&dev->lock);

	if (last_writer)
		wake_up_interruptible(&dev->read_wq);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t to_read, first, second;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0;
		}
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->read_wq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	to_read = min_t(size_t, count, dev->count);
	first = min_t(size_t, to_read, dev->cap - dev->tail);
	second = to_read - first;

	if (copy_to_user(buf, dev->buf + dev->tail, first) ||
	    (second && copy_to_user(buf + first, dev->buf, second))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->tail = (dev->tail + to_read) % dev->cap;
	WRITE_ONCE(dev->count, dev->count - to_read);
	mutex_unlock(&dev->lock);

	wake_up_interruptible(&dev->write_wq);
	return to_read;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t needed, to_write, first, second;

	if (count == 0)
		return 0;

	needed = (count <= ATOMIC_WRITE_MAX) ? count : 1;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->cap - dev->count < needed) {
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->write_wq,
					     dev->cap - READ_ONCE(dev->count) >= needed))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	to_write = min_t(size_t, count, dev->cap - dev->count);
	first = min_t(size_t, to_write, dev->cap - dev->head);
	second = to_write - first;

	if (copy_from_user(dev->buf + dev->head, buf, first) ||
	    (second && copy_from_user(dev->buf, buf + first, second))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->head = (dev->head + to_write) % dev->cap;
	WRITE_ONCE(dev->count, dev->count + to_write);
	mutex_unlock(&dev->lock);

	wake_up_interruptible(&dev->read_wq);
	return to_write;
}

static __poll_t sbpipe_poll(struct file *file, struct poll_table_struct *wait)
{
	struct sbpipe_dev *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->read_wq, wait);
	poll_wait(file, &dev->write_wq, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->cap)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int ret, i;

	if (capacity < ATOMIC_WRITE_MAX)
		return -EINVAL;

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sb_class = class_create("sbpipe");
#else
	sb_class = class_create(THIS_MODULE, "sbpipe");
#endif
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		devs[i].buf = kmalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].cap = capacity;
		devs[i].head = 0;
		devs[i].tail = 0;
		devs[i].count = 0;
		devs[i].writers = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].read_wq);
		init_waitqueue_head(&devs[i].write_wq);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret)
			goto err_buf;

		d = device_create(sb_class, NULL, sb_devt(i), NULL,
				  "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("sbpipe: loaded (%d devices, capacity=%u)\n", NDEVS, capacity);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_buf:
	mutex_destroy(&devs[i].lock);
	kfree(devs[i].buf);
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kfree(devs[i].buf);
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kfree(devs[i].buf);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe: pipe-like character device");
