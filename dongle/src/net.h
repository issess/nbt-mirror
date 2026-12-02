/* TCP server for the phone app plus the UDP discovery beacon. */
#ifndef NBT_NET_H
#define NBT_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "livefile.h"

typedef struct net net_t;

/* Appends "key=value\n" lines describing the daemon to buf. Returns the length. */
typedef size_t (*net_status_fn)(void *ctx, char *buf, size_t cap);

net_t *net_new(uint16_t port, const char *name);
void net_free(net_t *n);

/* Starts the server thread. Returns 0 or a negative errno. */
int net_start(net_t *n, livefile_t *lf, net_status_fn status, void *ctx);

/* Asks the phone for a key frame. Never blocks; callable from any thread. */
void net_request_key(void *net);

bool net_client_connected(net_t *n);

#endif
