#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/wait.h>
#include <linux/completion.h>
#include <linux/regulator/consumer.h>
#include <linux/device.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/uaccess.h>

#define INTERVAL_US 100 /* 默认100us周期 */

struct rt_jitter {
	void __iomem 		*pin_base;
	u32 __iomem 		*pin0_set_clr;
	u32 __iomem 		*pin1_set_clr;

	int			gpio0_pin;
	int			gpio1_pin;
	u32			gpio0_val;
	u32			gpio1_val;

	ktime_t			interval;

	void			(*test_cb)(void);

	void			(*timer_cb)(void);
	void			(*wait_cb)(void);

	struct hrtimer		hr_timer;
	struct wait_queue_head	wq;
	bool			data_ready;	/* just for wq */
	struct completion	done;

	struct regulator	*pin0_supply;
	struct regulator	*pin1_supply;

	struct device 		*dev;
};

static struct rt_jitter *rt_jitter;

#define RT_JITTER_MINOR_CNT	1
#define RT_JITTER_MINOR		0

static struct class *rt_jitter_class;
static int major;

#define pin_set(base, val)	do {	\
		typeof(*(base)) __val = READ_ONCE(*(base));	\
		WRITE_ONCE(*(base), __val | (val));	\
	} while (0) 
#define pin_clr(base, val)	do {	\
		typeof(*(base)) __val = READ_ONCE(*(base));	\
		WRITE_ONCE(*(base), __val ^ (val));	\
	} while (0)

#define pin0_set()	pin_set(rt_jitter->pin0_set_clr, rt_jitter->gpio0_val)
#define pin0_clr()	pin_clr(rt_jitter->pin0_set_clr, rt_jitter->gpio0_val)
#define pin1_set()	pin_set(rt_jitter->pin1_set_clr, rt_jitter->gpio1_val)
#define pin1_clr()	pin_clr(rt_jitter->pin1_set_clr, rt_jitter->gpio1_val)

static enum hrtimer_restart timer_callback(struct hrtimer *timer)
{
	rt_jitter->timer_cb();
	return HRTIMER_NORESTART;
}

static void wq_timer_callback(void)
{
	/**
	 * 1. 立即拉高GPIO (标记中断发生时刻)
	 * 注意：在中断上下文中操作GPIO必须是原子操作，不能睡眠
	 */ 
	pin0_set();

	/* 2. 唤醒用户空间进程 */
	rt_jitter->data_ready = 1;
	wake_up_interruptible(&rt_jitter->wq);
}

static void wq_wait_callback(void)
{
	wait_event_interruptible(rt_jitter->wq, rt_jitter->data_ready);
	rt_jitter->data_ready = 0;
}

static void comp_timer_callback(void)
{
	/**
	 * 1. 立即拉高GPIO (标记中断发生时刻)
	 * 注意：在中断上下文中操作GPIO必须是原子操作，不能睡眠
	 */ 
	pin0_set();

	/* 2. 唤醒用户空间进程 */
	complete(&rt_jitter->done);
}

static void comp_wait_callback(void)
{
	reinit_completion(&rt_jitter->done);
	wait_for_completion(&rt_jitter->done);
}

static void test_with_gpio1_callback(void)
{
	//pin1_set();

	hrtimer_start(&rt_jitter->hr_timer, rt_jitter->interval, 
		      HRTIMER_MODE_REL | HRTIMER_MODE_HARD);

	pin1_clr();

	rt_jitter->wait_cb();
}

static void test_without_gpio1_callback(void)
{
	hrtimer_start(&rt_jitter->hr_timer, rt_jitter->interval, 
		      HRTIMER_MODE_REL | HRTIMER_MODE_HARD);

	rt_jitter->wait_cb();
}

struct rt_jitter_data {
	__u64	gpio_paddr_base;	/* gpio 寄存器的物理地址 */
	__u32	length;			/* 映射长度，通常为页大小的倍数 */
	__s32	gpio0_set_clr_off;	/* gpio0 的 set&clear 寄存器偏移 */
	__s32	gpio1_set_clr_off;	/* gpio1 的 set&clear 寄存器偏移，如果不指定gpio1，则不生效 */

	/* gpio 在 pinctrl 芯片的编号，可不指定 gpio1 ，则必须设为 -1 */
	__s32	gpio0_pin, gpio1_pin;
	/* gpio 在 gpio0_set_clr_off 寄存器的值 */
	/* 如果不指定 gpio1 ，则 gpio1_val 不生效 */
	__u32	gpio0_val, gpio1_val;

	__s8	gpio0_regulator[16];	/* optional */
	__s8	gpio1_regulator[16];	/* optional */

	__u32	use_wq;			/* 1: wq, 0: completion */
	__s64	interval_us;
};

static int rt_jitter_setup_ioctl(void __user *arg)
{
	struct rt_jitter_data __user *data;
	int ret;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	if (copy_from_user(data, (void __user *)arg, sizeof(*data))) {
		ret = -EINVAL;
		goto free;
	}

	/* 1. 映射GPIO寄存器 */
	rt_jitter->pin_base = ioremap(data->gpio_paddr_base, data->length);
	if (!rt_jitter->pin_base) {
		pr_err("Failed to map GPIO base address\n");
		ret = -ENOMEM;
		goto free;
	}
	rt_jitter->pin0_set_clr = (u32 *)((u8 *)rt_jitter->pin_base + data->gpio0_set_clr_off);
	if (data->gpio1_pin >= 0)
		rt_jitter->pin1_set_clr = (u32 *)((u8 *)rt_jitter->pin_base + data->gpio1_set_clr_off);

	/* 2. 设置GPIO */
	ret = -ENODEV;
	if (data->gpio0_pin >= 0 && 
	    gpio_request(data->gpio0_pin, "rt_jitter_gpio0")) {
		pr_err("GPIO%d request failed\n", data->gpio0_pin);
		goto free_data;
	}
	if (data->gpio1_pin >= 0 && 
	    gpio_request(data->gpio1_pin, "rt_jitter_gpio1")) {
		pr_err("GPIO%d request failed\n", data->gpio1_pin);
		goto free_pin0;
	}
	rt_jitter->gpio0_pin = data->gpio0_pin;
	rt_jitter->gpio0_val = data->gpio0_val;
	if (data->gpio1_pin >= 0) {
		rt_jitter->gpio1_pin = data->gpio1_pin;
		rt_jitter->gpio1_val = data->gpio1_val;
	}

	/* 3. 获取GPIO供电 */
	if (data->gpio0_regulator[0]) {
		rt_jitter->pin0_supply = regulator_get(NULL, data->gpio0_regulator);
		if (IS_ERR(rt_jitter->pin0_supply)) {
			pr_err("Failed to get regulator for GPIO0: %s\n", data->gpio0_regulator);
			ret = PTR_ERR(rt_jitter->pin0_supply);
			goto free_pin1;
		}
	}
	if (data->gpio1_regulator[0]) {
		rt_jitter->pin1_supply = regulator_get(NULL, data->gpio1_regulator);
		if (IS_ERR(rt_jitter->pin1_supply)) {
			pr_err("Failed to get regulator for GPIO1: %s\n", data->gpio1_regulator);
			ret = PTR_ERR(rt_jitter->pin1_supply);
			goto free_pwr;
		}
	}

	/* 4. 设置回调 */
	rt_jitter->interval = ktime_set(0, data->interval_us * 1000);
	if (data->use_wq) {
		rt_jitter->timer_cb = wq_timer_callback;
		rt_jitter->wait_cb = wq_wait_callback;
	} else {
		rt_jitter->timer_cb = comp_timer_callback;
		rt_jitter->wait_cb = comp_wait_callback;
	}

	if (rt_jitter->gpio1_pin >=0)
		rt_jitter->test_cb = test_with_gpio1_callback;
	else
		rt_jitter->test_cb = test_without_gpio1_callback;

	return 0;

free_pwr:
	if (rt_jitter->pin1_supply)
		regulator_put(rt_jitter->pin1_supply);
	if (rt_jitter->pin0_supply)
		regulator_put(rt_jitter->pin0_supply);
free_pin1:
	if (rt_jitter->gpio1_pin >= 0)
		gpio_free(data->gpio1_pin);
free_pin0:
	if (rt_jitter->gpio0_pin >= 0)
		gpio_free(data->gpio0_pin);
free_data:
	iounmap(rt_jitter->pin_base);
free:
	kfree(data);
	return ret;
}

static int rt_jitter_preinit_ioctl(void)
{
	int ret;

	if (rt_jitter->pin0_supply) {
		ret = regulator_enable(rt_jitter->pin0_supply);
		if (ret)
			pr_err("Failed to enable regulator: %d\n", ret);
	}
	if (rt_jitter->pin1_supply) {
		ret = regulator_enable(rt_jitter->pin1_supply);
		if (ret)
			pr_err("Failed to enable regulator: %d\n", ret);
	}

	if (rt_jitter->gpio0_pin >= 0)
		gpio_direction_output(rt_jitter->gpio0_pin, 0);
	if (rt_jitter->gpio1_pin >= 0)
		gpio_direction_output(rt_jitter->gpio1_pin, 0);

	return 0;
}

#define RTJ_IOCTL_SETUP		0
#define RTJ_IOCTL_PRE_INIT	1

static long rt_jitter_ioctl(struct file *filp, unsigned int cmd,
			    unsigned long arg)
{
	int ret = 0;

	switch (cmd) {
	case RTJ_IOCTL_SETUP:
		ret = rt_jitter_setup_ioctl((void __user *)arg);
		break;
	case RTJ_IOCTL_PRE_INIT:
		ret = rt_jitter_preinit_ioctl();
		break;
	}

	return ret;
}

static ssize_t rt_jitter_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{
	rt_jitter->test_cb();
	return 0;
}

static int rt_jitter_release(struct inode *inode, struct file *filp)
{
	hrtimer_cancel(&rt_jitter->hr_timer);

	if (rt_jitter->pin0_supply)
		regulator_disable(rt_jitter->pin0_supply);
	if (rt_jitter->pin1_supply)
		regulator_disable(rt_jitter->pin1_supply);

	if (rt_jitter->pin0_supply) {
		regulator_put(rt_jitter->pin0_supply);
		rt_jitter->pin0_supply = NULL;
	}
	if (rt_jitter->pin1_supply) {
		regulator_put(rt_jitter->pin1_supply);
		rt_jitter->pin1_supply = NULL;
	}

	if (rt_jitter->gpio0_pin >= 0) {
		gpio_free(rt_jitter->gpio0_pin);
		rt_jitter->gpio0_pin = -1;
	}
	if (rt_jitter->gpio1_pin >= 0) {
		gpio_free(rt_jitter->gpio1_pin);
		rt_jitter->gpio1_pin = -1;
	}

	if (rt_jitter->pin_base) {
		iounmap(rt_jitter->pin_base);
		rt_jitter->pin_base = NULL;
	}

	return 0;
}

static struct file_operations fops = {
	.owner = THIS_MODULE,
	.read = rt_jitter_read,
	.release = rt_jitter_release,
	.unlocked_ioctl = rt_jitter_ioctl,
};

static int __init rt_jitter_init(void)
{
	struct device *jitter_dev;
	int ret;

	/* 1. 为 rt_jiffer_data 分配内存 */
	rt_jitter = kzalloc(sizeof(*rt_jitter), GFP_KERNEL);
	if (!rt_jitter) {
		pr_err("Failed to allocate jitter data\n");
		return -ENOMEM;
	}

	rt_jitter->gpio0_pin = -1;
	rt_jitter->gpio1_pin = -1;

	init_waitqueue_head(&rt_jitter->wq);
	init_completion(&rt_jitter->done);

	hrtimer_init(&rt_jitter->hr_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL | HRTIMER_MODE_HARD);
	rt_jitter->hr_timer.function = timer_callback;

	/* 2. 创建字符设备，模拟用户进程进入内核层 */
	major = register_chrdev(0, "jitter_dev", &fops);
	if (major < 0) {
		pr_err("Failed to register char device\n");
		ret = major;
		goto free_data;
	}
	rt_jitter_class = class_create(THIS_MODULE, "jitter_class");
	if (IS_ERR(rt_jitter_class)) {
		pr_err("Failed to create class\n");
		ret = PTR_ERR(rt_jitter_class);
		goto unreg_chr;
	}
	jitter_dev = device_create(rt_jitter_class, NULL, MKDEV(major, RT_JITTER_MINOR), NULL, "jitter_dev");
	if (IS_ERR(jitter_dev)) {
		pr_err("Failed to create device\n");
		ret = PTR_ERR(jitter_dev);
		goto destroy_class;
	}
	rt_jitter->dev = jitter_dev;

	pr_info("Jitter Kernel Module Loaded.\n");
	return 0;

destroy_class:
	class_destroy(rt_jitter_class);
unreg_chr:
	unregister_chrdev(major, "jitter_dev");
free_data:
	kfree(rt_jitter);
	return ret;
}

static void __exit rt_jitter_exit(void)
{
	device_destroy(rt_jitter_class, MKDEV(major, RT_JITTER_MINOR));
	class_destroy(rt_jitter_class);
	unregister_chrdev(major, "jitter_dev");

	kfree(rt_jitter);
	pr_info("Jitter Kernel Module Unloaded.\n");
}

module_init(rt_jitter_init);
module_exit(rt_jitter_exit);

MODULE_DESCRIPTION("Jitter Kernel Module");
MODULE_LICENSE("GPL");
