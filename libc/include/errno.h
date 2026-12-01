#pragma once

// Ported code includes this for the names; nothing here sets errno.
#define EINTR       4
#define EAGAIN      11
#define EWOULDBLOCK EAGAIN
#define EINPROGRESS 115
