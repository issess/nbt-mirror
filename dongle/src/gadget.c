#include "gadget.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"

#define CONFIGFS "/sys/kernel/config"
#define GADGET_ROOT CONFIGFS "/usb_gadget"
#define PATH_LEN 320

static void gpath(char *out, const gadget_cfg_t *cfg, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void gpath(char *out, const gadget_cfg_t *cfg, const char *fmt, ...)
{
    va_list ap;
    int n = snprintf(out, PATH_LEN, "%s/%s/", GADGET_ROOT, cfg->name);
    va_start(ap, fmt);
    vsnprintf(out + n, (size_t)(PATH_LEN - n), fmt, ap);
    va_end(ap);
}

static int write_str(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    ssize_t n = write(fd, value, strlen(value));
    int err = n < 0 ? -errno : 0;
    close(fd);
    return err;
}

static int write_attr(const gadget_cfg_t *cfg, const char *attr, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static int write_attr(const gadget_cfg_t *cfg, const char *attr, const char *fmt, ...)
{
    char path[PATH_LEN], value[128];
    va_list ap;
    gpath(path, cfg, "%s", attr);
    va_start(ap, fmt);
    vsnprintf(value, sizeof(value), fmt, ap);
    va_end(ap);
    int rc = write_str(path, value);
    if (rc < 0)
        LOGE("gadget: writing %s: %s", path, strerror(-rc));
    return rc;
}

static int make_dir(const gadget_cfg_t *cfg, const char *sub)
{
    char path[PATH_LEN];
    gpath(path, cfg, "%s", sub);
    if (mkdir(path, 0755) < 0 && errno != EEXIST) {
        LOGE("gadget: mkdir %s: %s", path, strerror(errno));
        return -errno;
    }
    return 0;
}

static void remove_dir(const gadget_cfg_t *cfg, const char *sub)
{
    char path[PATH_LEN];
    gpath(path, cfg, "%s", sub);
    if (rmdir(path) < 0 && errno != ENOENT)
        LOGD("gadget: rmdir %s: %s", path, strerror(errno));
}

static int find_udc(char *out, size_t cap)
{
    DIR *d = opendir("/sys/class/udc");
    if (!d)
        return -errno;
    struct dirent *e;
    int rc = -ENODEV;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(out, cap, "%.*s", (int)cap - 1, e->d_name);
        rc = 0;
        break;
    }
    closedir(d);
    return rc;
}

int gadget_create(const gadget_cfg_t *cfg)
{
    struct stat st;
    if (stat(GADGET_ROOT, &st) < 0) {
        /* configfs may not be mounted yet; libcomposite must be loaded for usb_gadget to exist. */
        if (mount("none", CONFIGFS, "configfs", 0, NULL) < 0 && errno != EBUSY)
            LOGD("gadget: mounting configfs: %s", strerror(errno));
        if (stat(GADGET_ROOT, &st) < 0) {
            LOGE("gadget: %s is missing; is the libcomposite module loaded?", GADGET_ROOT);
            return -ENOENT;
        }
    }

    gadget_destroy(cfg); /* leftovers of a run that did not exit cleanly */

    char path[PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s", GADGET_ROOT, cfg->name);
    if (mkdir(path, 0755) < 0) {
        LOGE("gadget: mkdir %s: %s", path, strerror(errno));
        return -errno;
    }

    int rc = 0;
    rc = rc ? rc : write_attr(cfg, "idVendor", "0x%04x", cfg->vid);
    rc = rc ? rc : write_attr(cfg, "idProduct", "0x%04x", cfg->pid);
    rc = rc ? rc : write_attr(cfg, "bcdDevice", "0x0100");
    rc = rc ? rc : write_attr(cfg, "bcdUSB", "0x0200");
    /* Class 0: the interface descriptor says what we are. */
    rc = rc ? rc : write_attr(cfg, "bDeviceClass", "0");
    rc = rc ? rc : write_attr(cfg, "bDeviceSubClass", "0");
    rc = rc ? rc : write_attr(cfg, "bDeviceProtocol", "0");
    rc = rc ? rc : make_dir(cfg, "strings/0x409");
    rc = rc ? rc : write_attr(cfg, "strings/0x409/manufacturer", "%s", cfg->manufacturer);
    rc = rc ? rc : write_attr(cfg, "strings/0x409/product", "%s", cfg->product);
    rc = rc ? rc : write_attr(cfg, "strings/0x409/serialnumber", "%s", cfg->serial);
    rc = rc ? rc : make_dir(cfg, "configs/c.1");
    rc = rc ? rc : make_dir(cfg, "configs/c.1/strings/0x409");
    rc = rc ? rc : write_attr(cfg, "configs/c.1/strings/0x409/configuration", "Mass Storage");
    rc = rc ? rc : write_attr(cfg, "configs/c.1/MaxPower", "500");
    if (rc < 0)
        goto fail;

    char func[64];
    snprintf(func, sizeof(func), "functions/ffs.%s", cfg->name);
    rc = make_dir(cfg, func);
    if (rc < 0) {
        LOGE("gadget: FunctionFS is not available (usb_f_fs module)");
        goto fail;
    }

    if (mkdir(cfg->ffs_dir, 0755) < 0 && errno != EEXIST) {
        rc = -errno;
        LOGE("gadget: mkdir %s: %s", cfg->ffs_dir, strerror(errno));
        goto fail;
    }
    if (mount(cfg->name, cfg->ffs_dir, "functionfs", 0, NULL) < 0) {
        rc = -errno;
        LOGE("gadget: mounting functionfs on %s: %s", cfg->ffs_dir, strerror(errno));
        goto fail;
    }
    return 0;

fail:
    gadget_destroy(cfg);
    return rc;
}

int gadget_bind(const gadget_cfg_t *cfg)
{
    char target[PATH_LEN], link[PATH_LEN], udc[64];

    gpath(target, cfg, "functions/ffs.%s", cfg->name);
    gpath(link, cfg, "configs/c.1/f1");
    if (symlink(target, link) < 0 && errno != EEXIST) {
        LOGE("gadget: linking function: %s", strerror(errno));
        return -errno;
    }

    if (cfg->udc[0]) {
        snprintf(udc, sizeof(udc), "%s", cfg->udc);
    } else {
        int rc = find_udc(udc, sizeof(udc));
        if (rc < 0) {
            LOGE("gadget: no USB device controller found; the board's USB port must be in "
                 "peripheral mode (Raspberry Pi: dtoverlay=dwc2)");
            return rc;
        }
    }
    int rc = write_attr(cfg, "UDC", "%s", udc);
    if (rc == 0)
        LOGI("gadget: bound to %s", udc);
    return rc;
}

void gadget_unbind(const gadget_cfg_t *cfg)
{
    char path[PATH_LEN];
    gpath(path, cfg, "UDC");
    /* An empty write detaches; errors mean it was not attached. */
    (void)write_str(path, "\n");
}

void gadget_destroy(const gadget_cfg_t *cfg)
{
    char path[PATH_LEN];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%s", GADGET_ROOT, cfg->name);
    if (stat(path, &st) == 0) {
        gadget_unbind(cfg);
        gpath(path, cfg, "configs/c.1/f1");
        if (unlink(path) < 0 && errno != ENOENT)
            LOGD("gadget: unlink %s: %s", path, strerror(errno));
    }

    if (umount2(cfg->ffs_dir, MNT_DETACH) < 0 && errno != EINVAL && errno != ENOENT)
        LOGD("gadget: umount %s: %s", cfg->ffs_dir, strerror(errno));
    (void)rmdir(cfg->ffs_dir); /* the mount point is ours; fails harmlessly if it is not empty */

    snprintf(path, sizeof(path), "%s/%s", GADGET_ROOT, cfg->name);
    if (stat(path, &st) < 0)
        return;

    char func[64];
    snprintf(func, sizeof(func), "functions/ffs.%s", cfg->name);
    remove_dir(cfg, "configs/c.1/strings/0x409");
    remove_dir(cfg, "configs/c.1");
    remove_dir(cfg, func);
    remove_dir(cfg, "strings/0x409");
    snprintf(path, sizeof(path), "%s/%s", GADGET_ROOT, cfg->name);
    if (rmdir(path) < 0 && errno != ENOENT)
        LOGW("gadget: removing %s: %s", path, strerror(errno));
}
