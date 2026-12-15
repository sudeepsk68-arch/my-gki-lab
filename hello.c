#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("gki-lab");
MODULE_DESCRIPTION("GKI 5.10 Stage 2 Load Test");
MODULE_VERSION("1.0");

static int __init hello_init(void)
{
    pr_info("gki_lab_test: loaded cleanly on 5.10 GKI\n");
    return 0;
}

static void __exit hello_exit(void)
{
    pr_info("gki_lab_test: unloaded cleanly\n");
}

module_init(hello_init);
module_exit(hello_exit);
