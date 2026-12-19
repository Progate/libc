#ifndef _SYS_PRCTL_H
#define _SYS_PRCTL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include <linux/prctl.h>

int prctl (int, ...);

#ifdef __cplusplus
}
#endif

#endif
