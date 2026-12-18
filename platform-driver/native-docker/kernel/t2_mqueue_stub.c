// SPDX-License-Identifier: GPL-2.0
/*
 * R89 has no CONFIG_POSIX_MQUEUE, and that option is a bool, so a module cannot add the mq_* system calls.
 * Every container runtime still mounts type "mqueue" at /dev/mqueue and refuses to start when the kernel has
 * no such filesystem. This registers an empty filesystem under that name so the mount succeeds. mq_open(3)
 * keeps returning ENOSYS, exactly as it does on R89 today. R90 with CONFIG_POSIX_MQUEUE=y replaces this.
 */
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/module.h>
#include <linux/magic.h>

static int t2_mq_fill_super(struct super_block *sb, struct fs_context *fc)
{
	static const struct tree_descr empty[] = { { "" } };

	return simple_fill_super(sb, 0x19800202 /* MQUEUE_MAGIC */, empty);
}

static int t2_mq_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, t2_mq_fill_super);
}

static const struct fs_context_operations t2_mq_ops = {
	.get_tree = t2_mq_get_tree,
};

static int t2_mq_init_fs_context(struct fs_context *fc)
{
	fc->ops = &t2_mq_ops;
	return 0;
}

static struct file_system_type t2_mq_fs = {
	.owner = THIS_MODULE,
	.name = "mqueue",
	.init_fs_context = t2_mq_init_fs_context,
	.kill_sb = kill_anon_super,
	.fs_flags = FS_USERNS_MOUNT,
};

static int __init t2_mq_init(void)
{
	return register_filesystem(&t2_mq_fs);
}

static void __exit t2_mq_exit(void)
{
	unregister_filesystem(&t2_mq_fs);
}

module_init(t2_mq_init);
module_exit(t2_mq_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Empty mqueue filesystem so container runtimes can start on R89");
MODULE_ALIAS_FS("mqueue");
