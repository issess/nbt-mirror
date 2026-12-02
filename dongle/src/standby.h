/*
 * Standby source: loops a small built-in clip while no phone is streaming,
 * so the files on the virtual disk always contain decodable video. A head
 * unit that indexes the disk before the phone connects must still recognise
 * the files as video.
 */
#ifndef NBT_STANDBY_H
#define NBT_STANDBY_H

#include "livefile.h"

typedef struct standby standby_t;

standby_t *standby_start(livefile_t *lf);
void standby_stop(standby_t *s);

#endif
