/* USB gadget setup through configfs: one configuration with one FunctionFS function. */
#ifndef NBT_GADGET_H
#define NBT_GADGET_H

#include <stdint.h>

typedef struct {
    char name[32];    /* gadget directory and FunctionFS instance name */
    char udc[64];     /* controller name; empty selects the first one */
    char ffs_dir[128]; /* where FunctionFS gets mounted */
    uint16_t vid;
    uint16_t pid;
    char manufacturer[64];
    char product[64];
    char serial[64];
} gadget_cfg_t;

/* Removes leftovers of a previous run, creates the gadget and mounts FunctionFS. */
int gadget_create(const gadget_cfg_t *cfg);

/* Attaches the gadget to the controller. Descriptors must be written first. */
int gadget_bind(const gadget_cfg_t *cfg);

/* Detaches from the controller; the host sees a disconnect. */
void gadget_unbind(const gadget_cfg_t *cfg);

/* Unmounts FunctionFS and removes the gadget. Endpoint files must be closed. */
void gadget_destroy(const gadget_cfg_t *cfg);

#endif
