/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 Dj */
/*
 * Backing-store file access. In C because the O_* flags are macro-derived and
 * absent from the Rust bindings.
 *
 * These files are the driver's own. Opens run under kernel credentials and
 * resolve from the root of userspace init, so access never depends on which
 * task triggered the operation: a keyctl(2) call from an unprivileged process
 * reaches unseal in that process's context, and without this the driver could
 * not read its own root-only store.
 */

#include <linux/cred.h>
#include <linux/blkdev.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/types.h>

#include "shim.h"

#define SEP_STATE_DIR_MAX	256
#define SEP_STATE_PATH_MAX	384
#define SEP_DEFAULT_STATE_DIR	"/var/lib"
#define SEP_LEGACY_STATE_PREFIX	"/var/lib/"

/*
 * Persistent host-state directory parameter. Defaults to "/var/lib" when
 * omitted or empty. Userspace can pass a custom persistent directory via
 * `apple-sep.state_dir=<path>` on systems with an ephemeral /var so the
 * identity keybag, machine ref-key, host-state store, xART guard records, and
 * catacombs persist durably across reboots.
 */
static char sep_state_dir_param[SEP_STATE_DIR_MAX] = SEP_DEFAULT_STATE_DIR;
module_param_string(state_dir, sep_state_dir_param,
		    sizeof(sep_state_dir_param), 0444);
MODULE_PARM_DESC(state_dir,
	"Directory for persistent SEP host-state files (keybag, refkey, host-state, xart guard, catacombs); default /var/lib");

static char sep_state_dir_active[SEP_STATE_DIR_MAX] = SEP_DEFAULT_STATE_DIR;

/*
 * Validates and normalizes @raw into @out (stripping trailing slashes).
 * Empty or NULL selects SEP_DEFAULT_STATE_DIR ("/var/lib").
 * Rejects relative paths, root "/", ".." path traversal components, control
 * characters, and whitespace so malformed module parameters fail closed and
 * cannot corrupt single-line sysfs diag output or escape the intended tree.
 */
int sep_store_validate_state_dir(const char *raw, char *out, size_t out_size)
{
	size_t len, i;

	if (!out || out_size < sizeof(SEP_DEFAULT_STATE_DIR))
		return -EINVAL;

	if (!raw || raw[0] == '\0') {
		strscpy(out, SEP_DEFAULT_STATE_DIR, out_size);
		return 0;
	}

	if (raw[0] != '/')
		return -EINVAL;

	len = strnlen(raw, out_size);
	if (len >= out_size)
		return -ENAMETOOLONG;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)raw[i];

		if (c < 0x21 || c == 0x7f)
			return -EINVAL;
	}

	/* Strip trailing slashes; refuse bare "/". */
	while (len > 1 && raw[len - 1] == '/')
		len--;
	if (len <= 1)
		return -EINVAL;

	/* Reject any ".." path component. */
	i = 0;
	while (i < len) {
		size_t start, comp_len;

		while (i < len && raw[i] == '/')
			i++;
		start = i;
		while (i < len && raw[i] != '/')
			i++;
		comp_len = i - start;
		if (comp_len == 2 && raw[start] == '.' && raw[start + 1] == '.')
			return -EINVAL;
	}

	memcpy(out, raw, len);
	out[len] = '\0';
	return 0;
}

/*
 * Rewrites legacy "/var/lib/<basename>" host-state paths to
 * "<state_dir>/<basename>". Device paths ("/dev/...") are left untouched.
 */
int sep_store_resolve_path(const char *state_dir, const char *path,
			   char *out, size_t out_size)
{
	char norm_dir[SEP_STATE_DIR_MAX];
	const size_t prefix_len = sizeof(SEP_LEGACY_STATE_PREFIX) - 1;
	int ret;

	if (!path || path[0] == '\0' || !out || out_size == 0)
		return -EINVAL;

	if (!strncmp(path, "/dev/", 5)) {
		if (strnlen(path, out_size) >= out_size)
			return -ENAMETOOLONG;
		strscpy(out, path, out_size);
		return 0;
	}

	ret = sep_store_validate_state_dir(state_dir, norm_dir, sizeof(norm_dir));
	if (ret)
		return ret;

	if (!strncmp(path, SEP_LEGACY_STATE_PREFIX, prefix_len)) {
		const char *base = path + prefix_len;

		if (base[0] == '\0' || strchr(base, '/') || !strcmp(base, ".") ||
		    !strcmp(base, ".."))
			return -EINVAL;
		ret = snprintf(out, out_size, "%s/%s", norm_dir, base);
		if (ret < 0 || (size_t)ret >= out_size)
			return -ENAMETOOLONG;
		return 0;
	}

	if (path[0] == '/') {
		if (strnlen(path, out_size) >= out_size)
			return -ENAMETOOLONG;
		strscpy(out, path, out_size);
		return 0;
	}

	if (strchr(path, '/') || !strcmp(path, ".") || !strcmp(path, ".."))
		return -EINVAL;
	ret = snprintf(out, out_size, "%s/%s", norm_dir, path);
	if (ret < 0 || (size_t)ret >= out_size)
		return -ENAMETOOLONG;
	return 0;
}

int sep_store_init_state_dir(void)
{
	char norm[SEP_STATE_DIR_MAX];
	int ret;

	ret = sep_store_validate_state_dir(sep_state_dir_param, norm, sizeof(norm));
	if (ret)
		return ret;
	strscpy(sep_state_dir_active, norm, sizeof(sep_state_dir_active));
	return 0;
}

const char *sep_store_state_dir(void)
{
	return sep_state_dir_active;
}

static struct file *open_as_kernel(const char *path, int flags, umode_t mode)
{
	const struct cred *old;
	struct cred *kern;
	struct file *f;
	struct path root;

	kern = prepare_kernel_cred(&init_task);
	if (!kern)
		return ERR_PTR(-ENOMEM);

	/*
	 * Resolve from the root of userspace init, which follows its
	 * switch_root. Kernel threads, init_task included, start in nullfs.
	 */
	get_fs_root(userspace_init_fs, &root);

	old = override_creds(kern);
	f = file_open_root(&root, path, flags, mode);
	put_cred(revert_creds(old));
	path_put(&root);

	return f;
}

static struct file *open_state_file(const char *path, int flags, umode_t mode)
{
	char resolved[SEP_STATE_PATH_MAX];
	int ret;

	ret = sep_store_resolve_path(sep_state_dir_active, path,
				     resolved, sizeof(resolved));
	if (ret)
		return ERR_PTR(ret);
	return open_as_kernel(resolved, flags, mode);
}

/* Opens the store, creating if absent. Mode 0600: the file is the driver's own. */
void *sep_store_open(const char *path)
{
	return open_state_file(path, O_RDWR | O_CREAT | O_LARGEFILE, 0600);
}

/*
 * As sep_store_open(), but reports whether this call created the file, so that
 * only a new file is ever initialised. Returns an error pointer on failure.
 */
void *sep_store_open_host(const char *path, bool *created)
{
	struct file *f;

	*created = false;
	f = open_state_file(path, O_RDWR | O_CREAT | O_EXCL | O_LARGEFILE, 0600);
	if (PTR_ERR_OR_ZERO(f) == -EEXIST)
		return open_state_file(path, O_RDWR | O_LARGEFILE, 0);
	if (!IS_ERR(f))
		*created = true;
	return f;
}

/*
 * Opens truncated to empty, for callers that rewrite the whole file each time,
 * so a shorter record cannot leave stale trailing bytes from a larger one.
 */
void *sep_store_open_trunc(const char *path)
{
	return open_state_file(path, O_RDWR | O_CREAT | O_TRUNC | O_LARGEFILE, 0600);
}

/* Admission check only: never create or truncate an existing record. */
void *sep_store_open_writable_existing(const char *path)
{
	struct file *f = open_state_file(path, O_WRONLY | O_LARGEFILE, 0);

	return IS_ERR(f) ? NULL : f;
}

/*
 * Opens an existing file read-only, returning an error pointer on failure.
 * O_RDONLY and no O_CREAT: the seed cannot be created, truncated or written.
 */
void *sep_store_open_ro(const char *path)
{
	return open_state_file(path, O_RDONLY | O_LARGEFILE, 0);
}

void *sep_store_open_block(const char *path, int writable)
{
	struct file *f = open_as_kernel(path,
					writable ? O_RDWR | O_LARGEFILE : O_RDONLY | O_LARGEFILE,
					0);

	if (IS_ERR(f))
		return NULL;
	if (!S_ISBLK(file_inode(f)->i_mode) ||
	    (writable && bdev_read_only(file_bdev(f)))) {
		filp_close(f, NULL);
		return NULL;
	}
	return f;
}

/*
 * Makes the next read of the store come from the disk. The page cache is part
 * of a hibernation image, and the store can change on disk after the image was
 * made, for example when another system runs in between. Closing the old handle
 * is not enough: a kernel thread's last fput() is deferred, and any other
 * opener of the partition keeps the cached pages as well. Pages that are being
 * written stay, so a write through another handle is never lost.
 */
static void sep_store_drop_cached(struct file *f)
{
	invalidate_bdev(file_bdev(f));
}

/* The platform driver of the SoC's embedded (ANS) NVMe controller. */
#define SEP_STORE_ANS_DRIVER "nvme-apple"

static int sep_store_bound_to_ans(struct device_driver *drv, void *data)
{
	const struct device *dev = data;

	/* The bus iterator holds drv live. The device's binding may change. */
	return !strcmp(drv->name, SEP_STORE_ANS_DRIVER) && READ_ONCE(dev->driver) == drv;
}

/*
 * Whether @dev, a disk's device, sits below the embedded NVMe controller. The
 * first platform-bus ancestor must be bound to the ANS driver: an NVMe
 * namespace's parent is its controller, whose parent is the ANS platform
 * device. A disk behind USB, PCIe/Thunderbolt or a loop device reaches a
 * different platform device, or none, and is refused.
 */
static bool sep_store_dev_is_internal(struct device *dev, const struct bus_type *bus)
{
	for (dev = dev->parent; dev; dev = dev->parent)
		if (dev->bus == bus)
			return bus_for_each_drv(bus, NULL, dev,
						 sep_store_bound_to_ans) == 1;
	return false;
}

static bool sep_store_matches_partition(struct device *dev, const char *label,
					const struct bus_type *bus)
{
	struct block_device *bdev;

	if (!dev->class || strcmp(dev->class->name, "block"))
		return false;
	bdev = dev_to_bdev(dev);
	return bdev_is_partition(bdev) && bdev->bd_meta_info &&
	       !strcmp(bdev->bd_meta_info->volname, label) &&
	       sep_store_dev_is_internal(disk_to_dev(bdev->bd_disk), bus);
}

struct sep_store_partition {
	const char *label;
	struct device *dev;
};

static int sep_store_find_partition(struct device *dev, void *data)
{
	struct sep_store_partition *part = data;

	if (sep_store_matches_partition(dev, part->label, &platform_bus_type)) {
		part->dev = get_device(dev);
		return 1;
	}
	return device_for_each_child(dev, data, sep_store_find_partition);
}

/* Runs under bus_for_each_drv(), which holds off the driver's unregistration. */
static int sep_store_find_on_ans(struct device_driver *drv, void *data)
{
	if (strcmp(drv->name, SEP_STORE_ANS_DRIVER))
		return 0;
	return driver_for_each_device(drv, NULL, data, sep_store_find_partition);
}

/*
 * Find the GPT label below ANS, without depending on a userspace device link.
 * Walk the controller's children because block_class is not exported to modules.
 *
 * The partition's own /dev node is opened, not its device number: a file from
 * bdev_file_open_by_dev() skips the open-time LSM check and carries the bdev
 * filesystem's label, so each later read or write would be checked against that
 * label and the task doing it.
 */
void *sep_store_open_internal_block(const char *label, int writable)
{
	struct sep_store_partition part = { .label = label };
	char node[sizeof("/dev/") + BDEVNAME_SIZE];
	struct file *f;

	bus_for_each_drv(&platform_bus_type, NULL, &part, sep_store_find_on_ans);
	if (!part.dev)
		return NULL;
	snprintf(node, sizeof(node), "/dev/%s", dev_name(part.dev));
	f = sep_store_open_block(node, writable);
	/* The node is only a name: what it opened must be the partition found. */
	if (f && (file_bdev(f) != dev_to_bdev(part.dev) ||
		  !sep_store_matches_partition(part.dev, label, &platform_bus_type))) {
		filp_close(f, NULL);
		f = NULL;
	}
	if (f)
		sep_store_drop_cached(f);
	put_device(part.dev);
	return f;
}

void sep_store_close(void *handle)
{
	if (handle)
		filp_close((struct file *)handle, NULL);
}

long long sep_store_size(void *handle)
{
	struct file *f = handle;

	if (S_ISBLK(file_inode(f)->i_mode))
		return bdev_nr_bytes(file_bdev(f));
	return i_size_read(file_inode(f));
}

long sep_store_read(void *handle, long long off, void *buf, size_t len)
{
	struct file *f = handle;
	loff_t pos = off;

	return kernel_read(f, buf, len, &pos);
}

long sep_store_write(void *handle, long long off, const void *buf,
			    size_t len)
{
	struct file *f = handle;
	loff_t pos = off;

	return kernel_write(f, buf, len, &pos);
}

int sep_store_sync(void *handle)
{
	return vfs_fsync((struct file *)handle, 0);
}

/*
 * Flushes the directory that holds an open store file. fsync() of the file
 * itself is not guaranteed to make its name in that directory durable, so a
 * file created this boot could be missing after a crash. Opened under kernel
 * credentials, as the file was.
 */
int sep_store_sync_parent(void *handle)
{
	struct file *f = handle;
	struct cred *kern;
	struct file *dir;
	struct path parent;
	int ret;

	kern = prepare_kernel_cred(&init_task);
	if (!kern)
		return -ENOMEM;

	/* The file holds its mount; the parent dentry is pinned until dput(). */
	parent.mnt = f->f_path.mnt;
	parent.dentry = dget_parent(f->f_path.dentry);
	dir = dentry_open(&parent, O_RDONLY | O_DIRECTORY, kern);
	dput(parent.dentry);
	put_cred(kern);
	if (IS_ERR(dir))
		return PTR_ERR(dir);

	ret = vfs_fsync(dir, 0);
	fput(dir);
	return ret;
}

/* Like the module's Rust tests, which need KUnit built in. */
#if IS_ENABLED(CONFIG_APPLE_SEP_KUNIT_TEST) && IS_BUILTIN(CONFIG_KUNIT)
#include "store_shim_test.c"
#endif
