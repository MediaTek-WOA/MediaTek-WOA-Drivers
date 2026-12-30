/* Minimal Windows <sys/ioctl.h> compatibility. No Linux ioctls are exposed. */
#ifndef _SYS_IOCTL_H_
#define _SYS_IOCTL_H_

#include <errno.h>
#include <stdarg.h>

#ifndef _IOC_NRBITS
#define _IOC_NRBITS     8
#define _IOC_TYPEBITS   8
#define _IOC_SIZEBITS   14
#define _IOC_DIRBITS    2
#define _IOC_NRSHIFT    0
#define _IOC_TYPESHIFT  (_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT  (_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT   (_IOC_SIZESHIFT + _IOC_SIZEBITS)
#define _IOC_NONE       0U
#define _IOC_WRITE      1U
#define _IOC_READ       2U
#define _IOC(dir,type,nr,size) \
   ((((dir) & 3U) << _IOC_DIRSHIFT) | \
    (((type) & 0xffU) << _IOC_TYPESHIFT) | \
    (((nr) & 0xffU) << _IOC_NRSHIFT) | \
    (((size) & 0x3fffU) << _IOC_SIZESHIFT))
#define _IO(type,nr)        _IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type,nr,size)  _IOC(_IOC_READ, (type), (nr), sizeof(size))
#define _IOW(type,nr,size)  _IOC(_IOC_WRITE, (type), (nr), sizeof(size))
#define _IOWR(type,nr,size) _IOC(_IOC_READ | _IOC_WRITE, (type), (nr), sizeof(size))
#endif

#ifdef __cplusplus
extern "C" {
#endif
static inline int
ioctl(int fd, unsigned long request, ...)
{
   (void)fd;
   (void)request;
   errno = ENOTTY;
   return -1;
}
#ifdef __cplusplus
}
#endif

#endif /* _SYS_IOCTL_H_ */
