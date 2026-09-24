// Intercepts drm_mode_page_flip_ioctl so a page flip can be delayed or
// refused, rather than merely observed.
//
// A kprobe can only watch: a pre-handler cannot cancel the call it is
// attached to, and it runs with preemption disabled so it cannot sleep
// either. This uses ftrace with IPMODIFY instead - the mechanism livepatch uses - to redirect the call to a
// replacement that runs in the caller's normal process context, where both
// sleeping and returning an error are legal.
//
// Nothing is intercepted until explicitly armed, every arm is bounded by both
// a flip count and a wall-clock watchdog, and the module never arms itself.
//
//   insmod flip_intercept.ko owner_uid=$(id -u)   (unprivileged arming)
//
//   echo "throttle 45 200 3000" > /sys/kernel/flip_intercept/arm
//                    count ^   ^ ms per flip  ^ watchdog ms
//   echo 1             > /sys/kernel/flip_intercept/disarm
//   cat                  /sys/kernel/flip_intercept/status

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/ftrace.h>
#include <linux/trace_recursion.h>
#include <linux/kprobes.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/atomic.h>
#include <linux/uidgid.h>
#include <linux/user_namespace.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("GazeGuard");
MODULE_DESCRIPTION("Delay or refuse DRM page flips via ftrace IPMODIFY");
MODULE_VERSION("0.1");

#define TARGET_SYMBOL   "drm_mode_page_flip_ioctl"

/* Hard ceilings. Deliberately low: an unbounded hold freezes the desktop with
 * no way for the user to interact. */
#define MAX_HOLD_MS     500
#define MAX_COUNT       2000
#define DEF_ARM_MS      3000
#define MAX_ARM_MS      15000   /* ceiling on how long an arm can last */

/* The override delays the flip and then lets it complete. Refusing it
 * instead does not prevent display at all: Present falls back to copying the
 * buffer into the scanout framebuffer, which is a GPU blit with no ioctl to
 * intercept. Refusing also makes Present tear down flip mode, a visible
 * mode change. Letting the flip succeed, just later, avoids both.
 *
 * Completing it means calling the original from inside the replacement,
 * which re-enters our own hook. A passthrough marker keyed on the calling
 * task suppresses the redirect for exactly that nested call. Getting this
 * wrong is an infinite recursion in the page-flip path, so the claim must
 * fail closed: no slot means fall back to refusing rather than calling. */
#define MAX_PASSTHRU 8
typedef int (*flip_fn_t)(void *, void *, void *);
static struct task_struct *passthru[MAX_PASSTHRU];

static int notrace pt_claim(void)
{
    int i;

    for (i = 0; i < MAX_PASSTHRU; i++)
        if (cmpxchg(&passthru[i], NULL, current) == NULL)
            return i;
    return -1;
}

static void notrace pt_release(int slot)
{
    if (slot >= 0)
        smp_store_release(&passthru[slot], NULL);
}

static bool notrace pt_active(void)
{
    int i;

    for (i = 0; i < MAX_PASSTHRU; i++)
        if (smp_load_acquire(&passthru[i]) == current)
            return true;
    return false;
}

/* Who may arm the throttle. Default 0 keeps arm/disarm root-only, which is
 * the safe default; loading with owner_uid=<your uid> hands write access to
 * that user so the mitigation supervisor can run unprivileged. Running an X
 * client that grabs the keyboard as root is worse than letting one user
 * throttle their own display, and the watchdog bounds the damage either way. */
static unsigned int owner_uid;
module_param(owner_uid, uint, 0444);
MODULE_PARM_DESC(owner_uid, "uid allowed to write arm/disarm (0 = root only)");

static unsigned long target_addr;
static struct kobject *ki_kobj;
static struct timer_list watchdog;

static atomic_t armed       = ATOMIC_INIT(0);
static atomic_t remaining   = ATOMIC_INIT(0);
static atomic_t in_flight   = ATOMIC_INIT(0);   /* threads inside the override */
static atomic_t n_seen      = ATOMIC_INIT(0);   /* every flip, armed or not */
static atomic_t n_intercept = ATOMIC_INIT(0);
static atomic_t n_passed    = ATOMIC_INIT(0);
static atomic_t n_completed = ATOMIC_INIT(0);   /* held then allowed through */
static atomic_t n_noslot    = ATOMIC_INIT(0);   /* passthrough unavailable */
static int hold_ms;
static int arm_ms    = DEF_ARM_MS;
static unsigned long armed_at;

/* Replacement for drm_mode_page_flip_ioctl. Reached by redirecting regs->ip,
 * so it runs in the caller's own context with the original arguments still in
 * place: sleeping is legal here, and the return value is the ioctl's.
 *
 * Arguments are taken as void* to stay ABI-compatible without pulling in the
 * DRM headers; they are not dereferenced.
 */
static int notrace flip_override(void *dev, void *data, void *file_priv)
{
    int delay, slot, ret;

    atomic_inc(&in_flight);

    delay = READ_ONCE(hold_ms);
    if (delay > MAX_HOLD_MS)
        delay = MAX_HOLD_MS;
    if (delay > 0)
        msleep(delay);          /* legal: normal process context */

    slot = pt_claim();
    if (slot < 0) {
        /* Fail closed. Calling without a passthrough slot would recurse into
         * this function forever. -EBUSY is a documented return from this
         * ioctl when a flip is pending, so callers already handle it. */
        atomic_inc(&n_noslot);
        ret = -EBUSY;
    } else {
        ret = ((flip_fn_t)target_addr)(dev, data, file_priv);
        pt_release(slot);
        atomic_inc(&n_completed);
    }

    atomic_dec(&in_flight);
    return ret;
}

static void disarm(const char *why)
{
    if (atomic_xchg(&armed, 0)) {
        atomic_set(&remaining, 0);
        pr_info("flip_intercept: disarmed (%s)\n", why);
    }
}

static void watchdog_fn(struct timer_list *t)
{
    disarm("watchdog");
}

static void notrace flip_hook(unsigned long ip, unsigned long parent_ip,
                              struct ftrace_ops *fops, struct ftrace_regs *fregs)
{
    struct pt_regs *regs;
    int bit;

    /* Our own nested call to the original: never redirect it. Checked first
     * and unconditionally, so this cannot be bypassed by any later state. */
    if (pt_active())
        return;

    atomic_inc(&n_seen);        /* passive: measures the real flip rate */

    if (!atomic_read(&armed))
        return;

    bit = ftrace_test_recursion_trylock(ip, parent_ip);
    if (bit < 0)
        return;

    regs = ftrace_get_regs(fregs);
    if (regs) {
        if (atomic_dec_if_positive(&remaining) >= 0) {
            atomic_inc(&n_intercept);
            /* Redirect into the replacement. Leaving regs->ip alone lets the
             * original run, so "allow" costs nothing. */
            regs->ip = (unsigned long)flip_override;
        } else {
            atomic_inc(&n_passed);
            atomic_set(&armed, 0);   /* budget spent */
        }
    }

    ftrace_test_recursion_unlock(bit);
}

static struct ftrace_ops ops __read_mostly = {
    .func  = flip_hook,
    .flags = FTRACE_OPS_FL_SAVE_REGS | FTRACE_OPS_FL_IPMODIFY,
};

/* Resolve a static symbol without kallsyms_lookup_name, which is not exported
 * on 5.15: register_kprobe() resolves .symbol_name internally and fills in
 * kp.addr. */
static unsigned long resolve_symbol(const char *name)
{
    struct kprobe kp = { .symbol_name = name };
    unsigned long addr = 0;

    if (register_kprobe(&kp) < 0)
        return 0;
    addr = (unsigned long)kp.addr;
    unregister_kprobe(&kp);
    return addr;
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    return sprintf(buf,
                   "armed       %s\n"
                   "hold_ms     %d\n"
                   "remaining   %d\n"
                   "in_flight   %d\n"
                   "seen        %d\n"
                   "intercepted %d\n"
                   "passed      %d\n"
                   "completed   %d\n"
                   "noslot      %d\n"
                   "arm_ms      %d\n"
                   "elapsed_ms  %u\n"
                   "target      %s @ %px\n",
                   atomic_read(&armed) ? "yes" : "no",
                   READ_ONCE(hold_ms),
                   atomic_read(&remaining),
                   atomic_read(&in_flight),
                   atomic_read(&n_seen),
                   atomic_read(&n_intercept),
                   atomic_read(&n_passed),
                   atomic_read(&n_completed),
                   atomic_read(&n_noslot),
                   READ_ONCE(arm_ms),
                   jiffies_to_msecs(jiffies - armed_at),
                   TARGET_SYMBOL, (void *)target_addr);
}

static ssize_t arm_store(struct kobject *kobj, struct kobj_attribute *attr,
                         const char *buf, size_t count)
{
    char what[16] = {0};        /* "throttle" is 8 chars plus NUL */
    int n = 0, d = 0, w = DEF_ARM_MS;
    int got = sscanf(buf, "%15s %d %d %d", what, &n, &d, &w);

    if (got < 2 || n <= 0)
        return -EINVAL;
    if (n > MAX_COUNT)
        n = MAX_COUNT;
    if (w <= 0)
        w = DEF_ARM_MS;
    if (w > MAX_ARM_MS)
        w = MAX_ARM_MS;

    if (strcmp(what, "throttle"))
        return -EINVAL;
    if (got < 3 || d <= 0)
        return -EINVAL;
    if (d > MAX_HOLD_MS)
        d = MAX_HOLD_MS;
    WRITE_ONCE(hold_ms, d);

    WRITE_ONCE(arm_ms, w);
    armed_at = jiffies;
    atomic_set(&remaining, n);
    atomic_set(&armed, 1);
    mod_timer(&watchdog, jiffies + msecs_to_jiffies(w));

    pr_info("flip_intercept: armed count=%d hold_ms=%d (watchdog %d ms)\n",
            n, READ_ONCE(hold_ms), w);
    return count;
}

static ssize_t disarm_store(struct kobject *kobj, struct kobj_attribute *attr,
                            const char *buf, size_t count)
{
    disarm("sysfs");
    return count;
}

static struct kobj_attribute status_attr = __ATTR(status, 0444, status_show, NULL);
static struct kobj_attribute arm_attr    = __ATTR(arm,    0200, NULL, arm_store);
static struct kobj_attribute disarm_attr = __ATTR(disarm, 0200, NULL, disarm_store);

static int __init flip_intercept_init(void)
{
    int ret;

    target_addr = resolve_symbol(TARGET_SYMBOL);
    if (!target_addr) {
        pr_err("flip_intercept: cannot resolve %s\n", TARGET_SYMBOL);
        return -ENOENT;
    }
    pr_info("flip_intercept: %s at %px\n", TARGET_SYMBOL, (void *)target_addr);

    ret = ftrace_set_filter_ip(&ops, target_addr, 0, 0);
    if (ret) {
        pr_err("flip_intercept: ftrace_set_filter_ip failed: %d "
               "(target may not be traceable)\n", ret);
        return ret;
    }

    ret = register_ftrace_function(&ops);
    if (ret) {
        pr_err("flip_intercept: register_ftrace_function failed: %d\n", ret);
        ftrace_set_filter_ip(&ops, target_addr, 1, 0);
        return ret;
    }

    timer_setup(&watchdog, watchdog_fn, 0);

    ki_kobj = kobject_create_and_add("flip_intercept", kernel_kobj);
    if (!ki_kobj) {
        del_timer_sync(&watchdog);
        unregister_ftrace_function(&ops);
        ftrace_set_filter_ip(&ops, target_addr, 1, 0);
        return -ENOMEM;
    }
    if (sysfs_create_file(ki_kobj, &status_attr.attr) ||
        sysfs_create_file(ki_kobj, &arm_attr.attr) ||
        sysfs_create_file(ki_kobj, &disarm_attr.attr))
        pr_warn("flip_intercept: some sysfs files could not be created\n");

    if (owner_uid) {
        kuid_t uid = make_kuid(&init_user_ns, owner_uid);
        kgid_t gid = make_kgid(&init_user_ns, owner_uid);
        int e1, e2;

        if (!uid_valid(uid) || !gid_valid(gid)) {
            pr_warn("flip_intercept: owner_uid=%u is not valid\n", owner_uid);
        } else {
            e1 = sysfs_file_change_owner(ki_kobj, "arm", uid, gid);
            e2 = sysfs_file_change_owner(ki_kobj, "disarm", uid, gid);
            if (e1 || e2)
                pr_warn("flip_intercept: chown of arm/disarm failed (%d, %d)\n",
                        e1, e2);
            else
                pr_info("flip_intercept: arm/disarm writable by uid %u\n",
                        owner_uid);
        }
    }

    pr_info("flip_intercept: loaded, NOT armed\n");
    pr_info("  arm:    echo \"throttle 45 200 3000\" > /sys/kernel/flip_intercept/arm\n");
    pr_info("  disarm: echo 1             > /sys/kernel/flip_intercept/disarm\n");
    return 0;
}

static void __exit flip_intercept_exit(void)
{
    int i;

    disarm("unload");
    del_timer_sync(&watchdog);
    unregister_ftrace_function(&ops);
    ftrace_set_filter_ip(&ops, target_addr, 1, 0);

    /* A thread redirected just before the unregister may still be inside
     * flip_override, which lives in this module's text. Wait for it. */
    for (i = 0; i < 300 && atomic_read(&in_flight) > 0; i++)
        msleep(10);
    if (atomic_read(&in_flight) > 0)
        pr_err("flip_intercept: %d thread(s) still in override at unload\n",
               atomic_read(&in_flight));
    msleep(50);

    if (ki_kobj) {
        sysfs_remove_file(ki_kobj, &status_attr.attr);
        sysfs_remove_file(ki_kobj, &arm_attr.attr);
        sysfs_remove_file(ki_kobj, &disarm_attr.attr);
        kobject_put(ki_kobj);
    }
    pr_info("flip_intercept: unloaded (intercepted %d, completed %d, noslot %d)\n",
            atomic_read(&n_intercept), atomic_read(&n_completed),
            atomic_read(&n_noslot));
}

module_init(flip_intercept_init);
module_exit(flip_intercept_exit);
