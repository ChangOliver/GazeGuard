#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/delay.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Frame freeze for virtio-gpu VM (hooks virtio_gpu_primary_plane_update)");
MODULE_VERSION("3.0");

static bool freeze_active = false;
static int  freeze_duration = 3;
static int  frame_delay_ms  = 200;
static struct timer_list unfreeze_timer;

module_param(freeze_duration, int, 0644);
MODULE_PARM_DESC(freeze_duration, "Freeze duration in seconds");

module_param(frame_delay_ms, int, 0644);
MODULE_PARM_DESC(frame_delay_ms, "Delay per frame in milliseconds");

static void unfreeze_callback(struct timer_list *t)
{
	WRITE_ONCE(freeze_active, false);
	pr_info("FREEZE_VM: Freeze ended after %d seconds\n", freeze_duration);
}


static int handler_plane_update(struct kprobe *p, struct pt_regs *regs)
{
	if (READ_ONCE(freeze_active))
		msleep(frame_delay_ms);
	return 0;
}

static struct kprobe kp_plane_update = {
	.symbol_name = "virtio_gpu_primary_plane_update",
	.pre_handler = handler_plane_update,
};

static ssize_t freeze_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	if (freeze_active) {
		pr_info("FREEZE_VM: Already active\n");
		return count;
	}

	WRITE_ONCE(freeze_active, true);
	pr_info("FREEZE_VM: Starting %d second freeze\n", freeze_duration);

	mod_timer(&unfreeze_timer, jiffies + msecs_to_jiffies(freeze_duration * 1000));

	return count;
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sprintf(buf, "%s\n", freeze_active ? "ACTIVE" : "INACTIVE");
}

static struct kobj_attribute freeze_attr = __ATTR(freeze, 0200, NULL, freeze_store);
static struct kobj_attribute status_attr = __ATTR(status, 0444, status_show, NULL);

static struct kobject *freeze_kobj;

static int __init freeze_vm_init(void)
{
	int ret;

	timer_setup(&unfreeze_timer, unfreeze_callback, 0);

	ret = register_kprobe(&kp_plane_update);
	if (ret < 0) {
		pr_err("FREEZE_VM: Failed to register kprobe on %s: %d\n",
		       kp_plane_update.symbol_name, ret);
		return ret;
	}

	freeze_kobj = kobject_create_and_add("freeze_vm", kernel_kobj);
	if (!freeze_kobj) {
		unregister_kprobe(&kp_plane_update);
		return -ENOMEM;
	}

	if (sysfs_create_file(freeze_kobj, &freeze_attr.attr) ||
	    sysfs_create_file(freeze_kobj, &status_attr.attr)) {
		kobject_put(freeze_kobj);
		unregister_kprobe(&kp_plane_update);
		return -ENOMEM;
	}

	pr_info("FREEZE_VM: Loaded, hooked %s (frame_delay_ms=%d, freeze_duration=%d)\n",
		kp_plane_update.symbol_name, frame_delay_ms, freeze_duration);
	pr_info("FREEZE_VM:   Trigger:  echo 1 > /sys/kernel/freeze_vm/freeze\n");
	pr_info("FREEZE_VM:   Delay/frame: echo N > /sys/module/freeze_vm/parameters/frame_delay_ms\n");
	pr_info("FREEZE_VM:   Duration:  echo N > /sys/module/freeze_vm/parameters/freeze_duration\n");
	return 0;
}

static void __exit freeze_vm_exit(void)
{
	WRITE_ONCE(freeze_active, false);
	del_timer_sync(&unfreeze_timer);
	unregister_kprobe(&kp_plane_update);

	if (freeze_kobj) {
		sysfs_remove_file(freeze_kobj, &freeze_attr.attr);
		sysfs_remove_file(freeze_kobj, &status_attr.attr);
		kobject_put(freeze_kobj);
	}

	pr_info("FREEZE_VM: Unloaded\n");
}

module_init(freeze_vm_init);
module_exit(freeze_vm_exit);
