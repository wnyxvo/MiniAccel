#include <linux/init.h>
#include <linux/module.h>

static int __init hello_miniaccel_init(void)
{
	pr_info("miniaccel week2: hello module loaded\n");
	return 0;
}

static void __exit hello_miniaccel_exit(void)
{
	pr_info("miniaccel week2: hello module unloaded\n");
}

module_init(hello_miniaccel_init);
module_exit(hello_miniaccel_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MiniAccel Week 2 kernel build experiment");
