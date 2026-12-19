#ifndef EMBODIOS_TYPES_H
#define EMBODIOS_TYPES_H
/* Hosted stand-in for kernel/include/embodios/types.h. The kernel header
 * defines the fixed-width types itself, which clashes with a hosted libc.
 * The shared EMG sources need nothing else from it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#endif /* EMBODIOS_TYPES_H */
