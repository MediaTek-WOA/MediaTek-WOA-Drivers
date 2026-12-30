/* Minimal Windows <poll.h> compatibility for Mesa's libsync users. */
#ifndef _POLL_H_
#define _POLL_H_

#include <stddef.h>

struct pollfd {
   int fd;
   short events;
   short revents;
};

typedef unsigned long nfds_t;

#ifndef POLLIN
#define POLLIN  0x0001
#define POLLERR 0x0008
#define POLLNVAL 0x0020
#endif

#ifdef __cplusplus
extern "C" {
#endif
int poll(struct pollfd *fds, nfds_t nfds, int timeout);
#ifdef __cplusplus
}
#endif

#endif /* _POLL_H_ */
