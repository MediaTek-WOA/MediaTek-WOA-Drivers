/* Minimal Windows <sys/mman.h> compatibility for the Mesa PanVK port. */
#ifndef _SYS_MMAN_H_
#define _SYS_MMAN_H_

#include <stddef.h>

#ifndef PROT_NONE
#define PROT_NONE  0
#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
#endif
#ifndef MAP_SHARED
#define MAP_SHARED  1
#define MAP_PRIVATE 2
#define MAP_FIXED   0x10
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
#ifndef MAP_FAILED
#define MAP_FAILED ((void *)-1)
#endif

#ifdef __cplusplus
extern "C" {
#endif
static inline int
mprotect(void *addr, size_t len, int prot)
{
   (void)addr;
   (void)len;
   (void)prot;
   return 0;
}
#ifdef __cplusplus
}
#endif

#endif /* _SYS_MMAN_H_ */
