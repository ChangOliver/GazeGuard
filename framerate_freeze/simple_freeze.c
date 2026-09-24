#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/delay.h>
#include <linux/atomic.h>

MODULE_LICENSE("GPL");

static bool freeze_active = false;
static int freeze_duration = 3;
static int frame_delay_ms = 2000;
static struct timer_list unfreeze_timer;

/* Instrumentation only: which ioctl path does this display stack actually
 * use? Under Wayland the compositor drives KMS with atomic commits and the
 * legacy page-flip probe never fires; under X11 the Xorg driver may use
 * either. Counting both tells us whether a legacy hook is viable here at
 * all. No sleeping, no side effects. */
static atomic_t hits_page_flip = ATOMIC_INIT(0);
static atomic_t hits_atomic = ATOMIC_INIT(0);
static bool atomic_probe_registered = false;

module_param(freeze_duration, int, 0644);
MODULE_PARM_DESC(freeze_duration, "Freeze duration in seconds");

module_param(frame_delay_ms, int, 0644);
MODULE_PARM_DESC(frame_delay_ms, "Delay per frame in milliseconds");

static void unfreeze_callback(struct timer_list *t)
{
    freeze_active = false;
    pr_info("SIMPLE_FREEZE: Freeze ended after %d seconds\n", freeze_duration);
}

static int handler_page_flip(struct kprobe *p, struct pt_regs *regs)
{
    atomic_inc(&hits_page_flip);
    if (freeze_active) {
        msleep(frame_delay_ms);
    }
    return 0;
}

static struct kprobe kp_page_flip = {
    .symbol_name = "drm_mode_page_flip_ioctl",
    .pre_handler = handler_page_flip,
};

static int handler_atomic(struct kprobe *p, struct pt_regs *regs)
{
    atomic_inc(&hits_atomic);
    return 0;
}

static struct kprobe kp_atomic = {
    .symbol_name = "drm_mode_atomic_ioctl",
    .pre_handler = handler_atomic,
};

static ssize_t freeze_store(struct kobject *kobj, struct kobj_attribute *attr,
                           const char *buf, size_t count)
{
    if (freeze_active) {
        pr_info("SIMPLE_FREEZE: Already active\n");
        return count;
    }
    
    freeze_active = true;
    pr_info("SIMPLE_FREEZE: Starting %d second freeze with %dms delays\n", 
            freeze_duration, frame_delay_ms);
    
    // Set timer to stop freeze
    mod_timer(&unfreeze_timer, jiffies + msecs_to_jiffies(freeze_duration * 1000));
    
    return count;
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    return sprintf(buf, "%s\n", freeze_active ? "ACTIVE" : "INACTIVE");
}

static ssize_t counters_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    return sprintf(buf,
                   "page_flip_ioctl %d\n"
                   "atomic_ioctl    %d%s\n",
                   atomic_read(&hits_page_flip),
                   atomic_read(&hits_atomic),
                   atomic_probe_registered ? "" : "  (probe not registered)");
}

static struct kobj_attribute freeze_attr = __ATTR(freeze, 0200, NULL, freeze_store);
static struct kobj_attribute status_attr = __ATTR(status, 0444, status_show, NULL);
static struct kobj_attribute counters_attr = __ATTR(counters, 0444, counters_show, NULL);

static struct kobject *freeze_kobj;

static int __init simple_freeze_init(void)
{
    int ret;
    
    pr_info("SIMPLE_FREEZE: Loading simple frame freezer\n");
    
    timer_setup(&unfreeze_timer, unfreeze_callback, 0);
    
    ret = register_kprobe(&kp_page_flip);
    if (ret < 0) {
        pr_err("SIMPLE_FREEZE: Failed to register kprobe: %d\n", ret);
        return ret;
    }

    /* Not fatal: the symbol may be absent on some kernels. */
    ret = register_kprobe(&kp_atomic);
    if (ret < 0) {
        pr_warn("SIMPLE_FREEZE: atomic ioctl probe unavailable: %d\n", ret);
    } else {
        atomic_probe_registered = true;
    }
    
    // Create sysfs interface
    freeze_kobj = kobject_create_and_add("simple_freeze", kernel_kobj);
    if (!freeze_kobj) {
        unregister_kprobe(&kp_page_flip);
        if (atomic_probe_registered) unregister_kprobe(&kp_atomic);
        return -ENOMEM;
    }
    
    sysfs_create_file(freeze_kobj, &freeze_attr.attr);
    sysfs_create_file(freeze_kobj, &status_attr.attr);
    sysfs_create_file(freeze_kobj, &counters_attr.attr);
    
    pr_info("SIMPLE_FREEZE\n");
    pr_info("  Start:  echo 1 > /sys/kernel/simple_freeze/freeze\n");
    pr_info("  Duration: echo N > /sys/module/simple_freeze/parameters/freeze_duration\n");
    pr_info("  Delay:    echo N > /sys/module/simple_freeze/parameters/frame_delay_ms\n");
    pr_info("  Counters: cat /sys/kernel/simple_freeze/counters\n");
    
    return 0;
}

static void __exit simple_freeze_exit(void)
{
    freeze_active = false;
    del_timer_sync(&unfreeze_timer);
    unregister_kprobe(&kp_page_flip);
    if (atomic_probe_registered) unregister_kprobe(&kp_atomic);
    
    if (freeze_kobj) {
        sysfs_remove_file(freeze_kobj, &freeze_attr.attr);
        sysfs_remove_file(freeze_kobj, &status_attr.attr);
        sysfs_remove_file(freeze_kobj, &counters_attr.attr);
        kobject_put(freeze_kobj);
    }
    
    pr_info("Unloaded\n");
}

module_init(simple_freeze_init);
module_exit(simple_freeze_exit);