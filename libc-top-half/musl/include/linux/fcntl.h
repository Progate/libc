#ifndef _LINUX_FCNTL_H
#define _LINUX_FCNTL_H

/* wasm32 reuses musl's open flags and flock layout. */
#include <fcntl.h>
#include <linux/openat2.h>

#define FD_PIDFS_ROOT (-10002)
#define FD_NSFS_ROOT (-10003)
#define FD_FAILFS_ROOT (-10004)
#define FD_INVALID (-10009)

#endif
