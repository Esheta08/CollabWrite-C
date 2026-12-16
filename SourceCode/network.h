#ifndef NETWORK_H
#define NETWORK_H

#include <stddef.h>

#define MAX_CLIENTS 32
#define BUFSIZE 8192
#define PORT 12345

/* Send the whole buffer, retrying on partial writes. Returns 0 on success, -1 on error. */
int send_all(int sock, const void *buf, size_t len);

#endif
