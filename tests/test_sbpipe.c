#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>

#define NDEVS       2
#define ATOMIC_MAX  64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default 4096)");

struct sbpipe_dev {
    struct cdev cdev;
    dev_t devt;

    char *buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;

    unsigned int readers;
    unsigned int writers;

    struct mutex lock;
    wait_queue_head_t rq;
    wait_queue_head_t wq;
};

static dev_t base_dev;
static struct class *sb_class;
static struct sbpipe_dev devs[NDEVS];

static int sbpipe_open(struct inode *inode, struct file *filp)
{
    struct sbpipe_dev *dev;
    int ret;

    dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
    filp->private_data = dev;

    ret = stream_open(inode, filp);
    if (ret)
        return ret;

    mutex_lock(&dev->lock);
    if (filp->f_mode & FMODE_WRITE)
        dev->writers++;
    if (filp->f_mode & FMODE_READ)
        dev->readers++;
    mutex_unlock(&dev->lock);

    return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;

	mutex_lock(&dev->lock);
	if (filp->f_mode & FMODE_READ)
		dev->readers--;
	if (filp->f_mode & FMODE_WRITE)
		dev->writers--;
	if (dev->writers == 0)
		wake_up_interruptible(&dev->rq);
	mutex_unlock(&dev->lock);

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
                           size_t req, loff_t *ppos)
{
    struct sbpipe_dev *dev = filp->private_data;
    size_t to_read, first, second;
    int ret;

    if (req == 0)
        return 0;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    while (dev->count == 0) {
        if (dev->writers == 0) {
            mutex_unlock(&dev->lock);
            return 0;
        }
        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            return -EAGAIN;
        }
        mutex_unlock(&dev->lock);
        ret = wait_event_interruptible(dev->rq,
                dev->count > 0 || dev->writers == 0);
        if (ret)
            return -ERESTARTSYS;
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
    }

    to_read = min(req, dev->count);
    first = min(to_read, dev->cap - dev->tail);
    second = to_read - first;

    if (copy_to_user(ubuf, dev->buf + dev->tail, first) ||
        (second > 0 && copy_to_user(ubuf + first, dev->buf, second))) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }

    dev->tail = (dev->tail + to_read) % dev->cap;
    dev->count -= to_read;

    mutex_unlock(&dev->lock);
    wake_up_interruptible(&dev->wq);
    return to_read;
}

#define SBPIPE_ATOMIC_MAX 64

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
                            size_t len, loff_t *ppos)
{
    struct sbpipe_dev *dev = filp->private_data;
    size_t need;
    size_t space, to_write, first;
    int ret;

    if (len == 0)
        return 0;

    need = (len <= SBPIPE_ATOMIC_MAX) ? len : 1;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    while ((dev->cap - dev->count) < need) {
        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            return -EAGAIN;
        }

        mutex_unlock(&dev->lock);

        ret = wait_event_interruptible(
            dev->wq,
            (dev->cap - dev->count) >= need
        );
        if (ret)
            return -ERESTARTSYS;

        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
    }

    space = dev->cap - dev->count;
    to_write = min(len, space);

    first = min(to_write, dev->cap - dev->head);
    if (copy_from_user(dev->buf + dev->head, buf, first)) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }
    if (to_write > first) {
        if (copy_from_user(dev->buf, buf + first, to_write - first)) {
            mutex_unlock(&dev->lock);
            return -EFAULT;
        }
    }

    dev->head = (dev->head + to_write) % dev->cap;
    dev->count += to_write;

    mutex_unlock(&dev->lock);
    wake_up_interruptible(&dev->rq);

    return to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
    struct sbpipe_dev *dev = filp->private_data;
    __poll_t mask = 0;

    poll_wait(filp, &dev->rq, wait);
    poll_wait(filp, &dev->wq, wait);

    mutex_lock(&dev->lock);
    if (dev->count > 0)
        mask |= EPOLLIN | EPOLLRDNORM;
    if (dev->count == 0 && dev->writers == 0)
        mask |= EPOLLHUP;
    if ((dev->cap - dev->count) > 0)
        mask |= EPOLLOUT | EPOLLWRNORM;
    mutex_unlock(&dev->lock);

    return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner   = THIS_MODULE,
    .open    = sbpipe_open,
    .release = sbpipe_release,
    .read    = sbpipe_read,
    .write   = sbpipe_write,
    .poll    = sbpipe_poll,
    .llseek  = no_llseek,
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int ret, i;

	if (capacity < ATOMIC_MAX) {
		pr_err("sbpipe: capacity must be >= %d, got %u\n",
		       ATOMIC_MAX, capacity);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		return ret;

	sb_class = class_create("sbpipe");
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		struct sbpipe_dev *dev = &devs[i];

		dev->devt = MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
		dev->cap = capacity;
		dev->head = 0;
		dev->tail = 0;
		dev->count = 0;
		dev->readers = 0;
		dev->writers = 0;

		dev->buf = kmalloc(dev->cap, GFP_KERNEL);
		if (!dev->buf) {
			ret = -ENOMEM;
			goto err_devices;
		}

		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->rq);
		init_waitqueue_head(&dev->wq);

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, dev->devt, 1);
		if (ret)
			goto err_kfree;

		d = device_create(sb_class, NULL, dev->devt, NULL, "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("sbpipe: loaded %d devices (capacity=%u)\n", NDEVS, capacity);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_kfree:
	kfree(devs[i].buf);
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, devs[i].devt);
		cdev_del(&devs[i].cdev);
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
		device_destroy(sb_class, devs[i].devt);
		cdev_del(&devs[i].cdev);
		kfree(devs[i].buf);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tran Thao Nguyen");
MODULE_DESCRIPTION("sbpipe: pipe-like character device driver with ring buffer");
