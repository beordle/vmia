#ifndef HOST_POSIX_CONTROL_MESSAGE_H
#define HOST_POSIX_CONTROL_MESSAGE_H

// Walks the control messages recvmsg returned. It replaces CMSG_FIRSTHDR and CMSG_NXTHDR: musl's
// CMSG_NXTHDR compares a size_t with a ptrdiff_t, which -Werror refuses in the caller, and neither
// C library promises that a header's cmsg_len stays inside the buffer. A header given here lies
// whole within msg_controllen, its cmsg_len included, so its data can be read up to cmsg_len.
// The step from one header to the next is CMSG_SPACE of the data's size, as RFC 3542 lays them out
// on Linux and on Darwin alike.

#include <stddef.h>
#include <sys/socket.h>

static inline struct cmsghdr *posix_control_at(const struct msghdr *message, size_t offset)
{
    size_t end = (size_t)message->msg_controllen;
    if (!message->msg_control || offset > end || end - offset < sizeof(struct cmsghdr)) return NULL;
    struct cmsghdr *header = (struct cmsghdr *)((unsigned char *)message->msg_control + offset);
    if ((size_t)header->cmsg_len < CMSG_LEN(0) || (size_t)header->cmsg_len > end - offset) return NULL;
    return header;
}

static inline struct cmsghdr *posix_control_first(const struct msghdr *message)
{
    return posix_control_at(message, 0);
}

static inline struct cmsghdr *posix_control_next(const struct msghdr *message, const struct cmsghdr *header)
{
    size_t offset = (size_t)((const unsigned char *)header - (const unsigned char *)message->msg_control);
    size_t step = CMSG_SPACE((size_t)header->cmsg_len - CMSG_LEN(0));
    if (step > (size_t)message->msg_controllen - offset) return NULL;
    return posix_control_at(message, offset + step);
}

#endif
