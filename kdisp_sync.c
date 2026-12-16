#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#define KDISP_DEV_NAME  "kdisp_sync"
#define KDISP_MAX_READ  4096
#define KDISP_FAST_BUF  512

struct kdisp_read_req {
    __s32 pid;
    __u32 size;
    __u64 addr;
    __u64 buf;
};

struct kdisp_mod_req {
    __s32 pid;
    __u32 reserved;
    __u64 base;
    char name[64];
};

#define KDISP_IOC_MAGIC    'K'
#define KDISP_IOC_READ_MEM _IOWR(KDISP_IOC_MAGIC, 1, struct kdisp_read_req)
#define KDISP_IOC_MOD_BASE _IOWR(KDISP_IOC_MAGIC, 2, struct kdisp_mod_req)

MODULE_LICENSE("GPL");
MODULE_AUTHOR("gki-lab");
MODULE_DESCRIPTION("Clean Read-Only GKI Memory Driver");
MODULE_VERSION("2.0");

static long kdisp_read_memory(struct kdisp_read_req *req)
{
    struct pid *pid_struct;
    struct task_struct *task;
    uint8_t fast_buf[KDISP_FAST_BUF];
    void *kbuf = fast_buf;
    bool allocated = false;
    int copied;
    long ret = 0;

    if (req->pid <= 0 || req->size == 0 || req->size > KDISP_MAX_READ ||
        !req->addr || !req->buf)
        return -EINVAL;

    pid_struct = find_get_pid(req->pid);
    if (!pid_struct)
        return -ESRCH;

    task = get_pid_task(pid_struct, PIDTYPE_PID);
    put_pid(pid_struct);
    if (!task)
        return -ESRCH;

    if (req->size > KDISP_FAST_BUF) {
        kbuf = kmalloc(req->size, GFP_KERNEL);
        if (!kbuf) {
            put_task_struct(task);
            return -ENOMEM;
        }
        allocated = true;
    }

    copied = access_process_vm(task, (unsigned long)req->addr, kbuf,
                               (int)req->size, 0);
    if (copied != (int)req->size) {
        ret = -EFAULT;
    } else if (copy_to_user((void __user *)(unsigned long)req->buf, kbuf,
                            req->size)) {
        ret = -EFAULT;
    }

    if (allocated)
        kfree(kbuf);
    put_task_struct(task);
    return ret;
}

static long kdisp_get_module_base(struct kdisp_mod_req *req)
{
    struct pid *pid_struct;
    struct task_struct *task;
    struct mm_struct *mm;
    struct vm_area_struct *vma;
    __u64 base = 0;

    if (req->pid <= 0)
        return -EINVAL;

    req->name[sizeof(req->name) - 1] = '\0';
    if (req->name[0] == '\0')
        return -EINVAL;

    pid_struct = find_get_pid(req->pid);
    if (!pid_struct)
        return -ESRCH;

    task = get_pid_task(pid_struct, PIDTYPE_PID);
    put_pid(pid_struct);
    if (!task)
        return -ESRCH;

    mm = get_task_mm(task);
    put_task_struct(task);
    if (!mm)
        return -ESRCH;

    mmap_read_lock(mm);
    for (vma = mm->mmap; vma; vma = vma->vm_next) {
        if (vma->vm_file && vma->vm_file->f_path.dentry &&
            vma->vm_file->f_path.dentry->d_name.name) {
            const char *fname =
                (const char *)vma->vm_file->f_path.dentry->d_name.name;
            if (strcmp(fname, req->name) == 0) {
                if (!base || (__u64)vma->vm_start < base)
                    base = (__u64)vma->vm_start;
            }
        }
    }
    mmap_read_unlock(mm);
    mmput(mm);

    if (!base)
        return -ENOENT;

    req->base = base;
    return 0;
}

static long kdisp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    long ret;

    if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
        return -EPERM;

    switch (cmd) {
    case KDISP_IOC_READ_MEM: {
        struct kdisp_read_req req;
        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;
        return kdisp_read_memory(&req);
    }
    case KDISP_IOC_MOD_BASE: {
        struct kdisp_mod_req req;
        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;
        ret = kdisp_get_module_base(&req);
        if (ret == 0 && copy_to_user((void __user *)arg, &req, sizeof(req)))
            return -EFAULT;
        return ret;
    }
    default:
        return -ENOTTY;
    }
}

static const struct file_operations kdisp_fops = {
    .owner          = THIS_MODULE,
    .unlocked_ioctl = kdisp_ioctl,
};

static struct miscdevice kdisp_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = KDISP_DEV_NAME,
    .fops  = &kdisp_fops,
    .mode  = 0600,
};

static int __init kdisp_init(void)
{
    return misc_register(&kdisp_misc);
}

static void __exit kdisp_exit(void)
{
    misc_deregister(&kdisp_misc);
}

module_init(kdisp_init);
module_exit(kdisp_exit);
