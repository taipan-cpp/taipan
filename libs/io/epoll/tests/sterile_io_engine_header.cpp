// SPDX-License-Identifier: MIT
// libs/io/epoll/tests/sterile_io_engine_header.cpp — compile-time sterility
// guard for the taipan::core IoEngine port header.
//
// This TU includes NOTHING but the port header: if taipan/core/io_engine.hpp
// were to pull <sys/epoll.h>, <sys/socket.h> or <unistd.h>, the corresponding
// feature macros below would already be defined and the build fails here —
// the generic subdomain (libs/web_core) stays POSIX-header-free.

#include "taipan/core/io_engine.hpp"

#if defined(EPOLL_CLOEXEC) || defined(EPOLLIN) || defined(EPOLLOUT) || defined(_SYS_EPOLL_H)
#  error "taipan/core/io_engine.hpp leaks <sys/epoll.h> into the generic subdomain"
#endif
#if defined(AF_UNIX) || defined(SOCK_STREAM) || defined(SOCK_NONBLOCK) || defined(_SYS_SOCKET_H)
#  error "taipan/core/io_engine.hpp leaks <sys/socket.h> into the generic subdomain"
#endif
#if defined(STDIN_FILENO) || defined(_UNISTD_H) || defined(_POSIX_VERSION)
#  error "taipan/core/io_engine.hpp leaks <unistd.h> into the generic subdomain"
#endif

// TU marker: the assertions above are enforced at preprocessing time.