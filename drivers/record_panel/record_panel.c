// SPDX-License-Identifier: GPL-2.0
/*
 * 录像面板驱动：一个按键、两个指示灯，对应用提供 /dev/record_panel。
 *
 * 按键的处理过程：
 *   GPIO 双边沿中断 -> 推迟 debounce_ms 后读电平 -> 状态变了就放入事件队列 -> 唤醒 read/poll
 *
 * 驱动只报告“按下/松开”和设置灯，什么时候录像由应用决定。
 */
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "record_panel.h"

#define DEFAULT_DEBOUNCE_MS 20
#define EVENT_QUEUE_SIZE 16	/* 必须是 2 的幂 */

struct record_panel {
	/*
	 * 设备解绑时文件可能还开着，所以结构体不能用 devm 分配：
	 * 驱动和打开的文件各持有一个引用，最后一个释放时才回收内存。
	 */
	struct kref ref;
	struct device *dev;
	struct miscdevice misc;

	struct gpio_desc *key;
	struct gpio_desc *record_led;
	struct gpio_desc *error_led;
	int irq;

	struct delayed_work debounce_work;
	unsigned int debounce_ms;
	int pressed;		/* 消抖后的状态，probe 之后只在 debounce_work 中访问 */

	DECLARE_KFIFO(events, struct record_panel_event, EVENT_QUEUE_SIZE);
	spinlock_t events_lock;	/* 保护 events */
	wait_queue_head_t wait;

	struct mutex lock;	/* 保护 opened、gone 的修改和灯的操作 */
	bool opened;
	bool gone;		/* 设备已解绑，GPIO 不能再用 */
};

static void record_panel_free(struct kref *ref)
{
	kfree(container_of(ref, struct record_panel, ref));
}

/* 调用者持有 panel->lock，并确认设备没有解绑 */
static void record_panel_set_leds(struct record_panel *panel, u32 state)
{
	gpiod_set_value_cansleep(panel->record_led, state == RECORD_PANEL_RECORDING);
	gpiod_set_value_cansleep(panel->error_led, state == RECORD_PANEL_ERROR);
}

/* 每次抖动都会重新计时，电平稳定 debounce_ms 之后 debounce_work 才会执行 */
static irqreturn_t record_panel_irq(int irq, void *data)
{
	struct record_panel *panel = data;

	mod_delayed_work(system_wq, &panel->debounce_work,
			 msecs_to_jiffies(panel->debounce_ms));
	return IRQ_HANDLED;
}

static void record_panel_debounce(struct work_struct *work)
{
	struct record_panel *panel =
		container_of(to_delayed_work(work), struct record_panel, debounce_work);
	struct record_panel_event event = {};
	int pressed = gpiod_get_value_cansleep(panel->key);

	if (pressed < 0) {
		dev_warn_ratelimited(panel->dev, "read key failed: %d\n", pressed);
		return;
	}
	if (pressed == panel->pressed)
		return;

	panel->pressed = pressed;
	event.time_ns = ktime_get_ns();
	event.pressed = pressed;
	if (!kfifo_in_spinlocked(&panel->events, &event, 1, &panel->events_lock))
		dev_warn_ratelimited(panel->dev, "event queue full, event dropped\n");
	wake_up_interruptible(&panel->wait);
}

static int record_panel_open(struct inode *inode, struct file *file)
{
	/* misc_open 把 private_data 设为 miscdevice；它与 misc_deregister 互斥，此时结构体一定有效 */
	struct record_panel *panel =
		container_of(file->private_data, struct record_panel, misc);
	int ret = 0;

	mutex_lock(&panel->lock);
	if (panel->gone) {
		ret = -ENODEV;
	} else if (panel->opened) {
		ret = -EBUSY;	/* 只允许一个使用者，否则按键事件会被分走 */
	} else {
		/* 丢掉打开之前的按键，避免程序一启动就开始录像 */
		spin_lock_irq(&panel->events_lock);
		kfifo_reset(&panel->events);
		spin_unlock_irq(&panel->events_lock);

		panel->opened = true;
		kref_get(&panel->ref);
		file->private_data = panel;
	}
	mutex_unlock(&panel->lock);

	return ret ? ret : nonseekable_open(inode, file);
}

static int record_panel_release(struct inode *inode, struct file *file)
{
	struct record_panel *panel = file->private_data;

	mutex_lock(&panel->lock);
	panel->opened = false;
	/* 应用退出后没人更新状态，熄灯比停在错误的状态好 */
	if (!panel->gone)
		record_panel_set_leds(panel, RECORD_PANEL_IDLE);
	mutex_unlock(&panel->lock);

	kref_put(&panel->ref, record_panel_free);
	return 0;
}

static ssize_t record_panel_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct record_panel *panel = file->private_data;
	struct record_panel_event event;
	int ret;

	if (count < sizeof(event))
		return -EINVAL;

	/* 被唤醒后事件可能已被同一文件的另一个线程取走，所以要循环 */
	for (;;) {
		if (READ_ONCE(panel->gone))
			return -ENODEV;
		if (kfifo_out_spinlocked(&panel->events, &event, 1, &panel->events_lock))
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(panel->wait,
					       !kfifo_is_empty(&panel->events) ||
					       READ_ONCE(panel->gone));
		if (ret)
			return ret;
	}

	if (copy_to_user(buf, &event, sizeof(event)))
		return -EFAULT;
	return sizeof(event);
}

static __poll_t record_panel_poll(struct file *file, poll_table *wait)
{
	struct record_panel *panel = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &panel->wait, wait);
	if (!kfifo_is_empty(&panel->events))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (READ_ONCE(panel->gone))
		mask |= EPOLLERR | EPOLLHUP;
	return mask;
}

static long record_panel_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct record_panel *panel = file->private_data;
	long ret = 0;
	u32 state;

	if (cmd != RECORD_PANEL_SET_STATE)
		return -ENOTTY;
	if (get_user(state, (__u32 __user *)arg))
		return -EFAULT;
	if (state > RECORD_PANEL_ERROR)
		return -EINVAL;

	mutex_lock(&panel->lock);
	if (panel->gone)
		ret = -ENODEV;
	else
		record_panel_set_leds(panel, state);
	mutex_unlock(&panel->lock);
	return ret;
}

static const struct file_operations record_panel_fops = {
	.owner = THIS_MODULE,
	.open = record_panel_open,
	.release = record_panel_release,
	.read = record_panel_read,
	.poll = record_panel_poll,
	.unlocked_ioctl = record_panel_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = no_llseek,
};

static int record_panel_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct record_panel *panel;
	u32 debounce_ms = DEFAULT_DEBOUNCE_MS;
	int ret;

	panel = kzalloc(sizeof(*panel), GFP_KERNEL);
	if (!panel)
		return -ENOMEM;

	kref_init(&panel->ref);
	mutex_init(&panel->lock);
	spin_lock_init(&panel->events_lock);
	INIT_KFIFO(panel->events);
	init_waitqueue_head(&panel->wait);
	INIT_DELAYED_WORK(&panel->debounce_work, record_panel_debounce);
	panel->dev = dev;

	/* 没有这个属性时保留默认值 */
	device_property_read_u32(dev, "debounce-interval", &debounce_ms);
	panel->debounce_ms = debounce_ms;

	panel->key = devm_gpiod_get(dev, "key", GPIOD_IN);
	if (IS_ERR(panel->key)) {
		ret = dev_err_probe(dev, PTR_ERR(panel->key), "get key gpio failed\n");
		goto err_put;
	}
	panel->record_led = devm_gpiod_get(dev, "record-led", GPIOD_OUT_LOW);
	if (IS_ERR(panel->record_led)) {
		ret = dev_err_probe(dev, PTR_ERR(panel->record_led), "get record led failed\n");
		goto err_put;
	}
	panel->error_led = devm_gpiod_get(dev, "error-led", GPIOD_OUT_LOW);
	if (IS_ERR(panel->error_led)) {
		ret = dev_err_probe(dev, PTR_ERR(panel->error_led), "get error led failed\n");
		goto err_put;
	}

	ret = gpiod_get_value_cansleep(panel->key);
	if (ret < 0) {
		dev_err(dev, "read key failed: %d\n", ret);
		goto err_put;
	}
	panel->pressed = ret;

	panel->irq = gpiod_to_irq(panel->key);
	if (panel->irq < 0) {
		ret = dev_err_probe(dev, panel->irq, "get key irq failed\n");
		goto err_put;
	}
	/* 不用 devm：remove 中必须先释放中断，再取消 debounce_work */
	ret = request_irq(panel->irq, record_panel_irq,
			  IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING, dev_name(dev), panel);
	if (ret) {
		dev_err(dev, "request irq %d failed: %d\n", panel->irq, ret);
		goto err_put;
	}

	platform_set_drvdata(pdev, panel);
	panel->misc.minor = MISC_DYNAMIC_MINOR;
	panel->misc.name = "record_panel";
	panel->misc.fops = &record_panel_fops;
	panel->misc.parent = dev;
	/* 放在最后：注册成功后应用随时可能打开设备 */
	ret = misc_register(&panel->misc);
	if (ret) {
		dev_err(dev, "register misc device failed: %d\n", ret);
		goto err_irq;
	}

	dev_info(dev, "ready, irq=%d debounce=%ums\n", panel->irq, panel->debounce_ms);
	return 0;

err_irq:
	free_irq(panel->irq, panel);
	cancel_delayed_work_sync(&panel->debounce_work);
err_put:
	kref_put(&panel->ref, record_panel_free);
	return ret;
}

static int record_panel_remove(struct platform_device *pdev)
{
	struct record_panel *panel = platform_get_drvdata(pdev);

	/* 1. 之后的 read、ioctl 都返回 -ENODEV，不再碰 GPIO */
	mutex_lock(&panel->lock);
	WRITE_ONCE(panel->gone, true);
	record_panel_set_leds(panel, RECORD_PANEL_IDLE);
	mutex_unlock(&panel->lock);

	/* 2. 不再接受新的打开 */
	misc_deregister(&panel->misc);

	/* 3. 先停中断再取消延时任务，顺序反了任务可能又被中断启动 */
	free_irq(panel->irq, panel);
	cancel_delayed_work_sync(&panel->debounce_work);

	/* 4. 唤醒还在等按键的进程，让它看到 gone 后退出 */
	wake_up_interruptible_all(&panel->wait);

	/* GPIO 在本函数返回后由 devm 释放 */
	kref_put(&panel->ref, record_panel_free);
	return 0;
}

static const struct of_device_id record_panel_of_match[] = {
	{ .compatible = "bodycam,record-panel" },
	{ }
};
MODULE_DEVICE_TABLE(of, record_panel_of_match);

static struct platform_driver record_panel_driver = {
	.probe = record_panel_probe,
	.remove = record_panel_remove,
	.driver = {
		.name = "record_panel",
		.of_match_table = record_panel_of_match,
	},
};
module_platform_driver(record_panel_driver);

MODULE_DESCRIPTION("Body camera record key and indicator LEDs");
MODULE_LICENSE("GPL");
