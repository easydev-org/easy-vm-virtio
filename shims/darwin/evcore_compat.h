/* Compatibility shims for building against the PureDarwin newer-family headers. */
#include <sys/types.h>
#ifndef _KPI_IFNET_TYPES
#define _KPI_IFNET_TYPES
typedef u_int32_t ifnet_ctl_cmd_t;
#endif
