/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    QoreGitStream.cpp

    Qore Git Module - socket stream for the connections of libgit2

    Copyright (C) 2026 Qore Technologies, s.r.o.

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the "Software"),
    to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense,
    and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.
*/


#include "QoreGitStream.h"

#include <qore/QoreSandboxManager.h>

#include <git2/sys/stream.h>
// git_error_set_str() is in <git2/sys/errors.h> from libgit2 1.6 on (see QoreGitMemoryRefDB.cpp)
#if defined(__has_include)
#  if __has_include(<git2/sys/errors.h>)
#    include <git2/sys/errors.h>
#  endif
#endif

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

// the version macros of the headers: LIBGIT2_VER_* before libgit2 1.9, LIBGIT2_VERSION_* from 1.9 on
#if defined(LIBGIT2_VERSION_MAJOR)
#define QORE_LIBGIT2_MAJOR LIBGIT2_VERSION_MAJOR
#define QORE_LIBGIT2_MINOR LIBGIT2_VERSION_MINOR
#else
#define QORE_LIBGIT2_MAJOR LIBGIT2_VER_MAJOR
#define QORE_LIBGIT2_MINOR LIBGIT2_VER_MINOR
#endif

//! True if the module is built with the headers of the given release of libgit2 or a newer one
#define QORE_LIBGIT2_FROM(major, minor) \
    (QORE_LIBGIT2_MAJOR > (major) || (QORE_LIBGIT2_MAJOR == (major) && QORE_LIBGIT2_MINOR >= (minor)))

namespace {
//! The layout of libgit2's private socket stream (\c git_socket_stream in src/libgit2/streams/socket.h)
/** libgit2's libssh2 transport casts the stream that \c git_socket_stream_new() gives it to \c git_socket_stream and
    hands its descriptor (\c s) to libssh2 (\c _git_ssh_session_create() in src/libgit2/transports/ssh_libssh2.c;
    src/libgit2/transports/ssh.c before 1.8), so a stream registered for \c GIT_STREAM_STANDARD must have this
    layout, or the ssh transport reads another field as its descriptor.

    Verified by reading the sources of every release in VerifiedReleases (1.5.0 to 1.9.8): the structure is
    identical (the public git_stream first, then host, port and the descriptor), the cast of the ssh transport is
    the only use of it outside libgit2's own stream functions and reads only \c s, and every connection that libgit2
    makes for a network transport is made with \c git_socket_stream_new(), which takes the registered stream; the only
    host name lookup of libgit2 is in its own stream.  An SSH transport that starts the \c ssh program makes none
    (see qore_git_stream_used_for_ssh()).  A libgit2 release that is not in the list does not get the
    stream (see qore_git_stream_register()): it must be read again before it is added.
*/
struct QoreGitSocketStream {
    git_stream parent;
    char* host;
    char* port;
    int s;
};

//! A libgit2 release
struct QoreGitRelease {
    int major;
    int minor;
    int rev;
};

//! The libgit2 releases whose private socket stream layout was verified (see QoreGitSocketStream)
constexpr QoreGitRelease VerifiedReleases[] = {
    {1, 5, 0}, {1, 5, 1}, {1, 5, 2},
    {1, 6, 1}, {1, 6, 2}, {1, 6, 3}, {1, 6, 4}, {1, 6, 5},
    {1, 7, 0}, {1, 7, 1}, {1, 7, 2},
    {1, 8, 0}, {1, 8, 1}, {1, 8, 2}, {1, 8, 3}, {1, 8, 4}, {1, 8, 5}, {1, 8, 6}, {1, 8, 7}, {1, 8, 8},
    {1, 9, 0}, {1, 9, 1}, {1, 9, 2}, {1, 9, 3}, {1, 9, 4}, {1, 9, 5}, {1, 9, 6}, {1, 9, 7}, {1, 9, 8},
};

//! The sink of the calling thread for the exceptions of a connection (see QoreGitStreamSinkHelper)
thread_local ExceptionSink* stream_xsink = nullptr;

//! The error code of a timeout (GIT_TIMEOUT from libgit2 1.7 on; an error like any other for an older release)
constexpr int StreamTimeout = -37;

//! True if the stream is registered
std::atomic<bool> stream_registered{false};

//! The timeout of a stream for a connection in milliseconds, or 0; libgit2 has timeouts from release 1.7 on
int stream_get_connect_timeout([[maybe_unused]] const git_stream& stream) {
#if QORE_LIBGIT2_FROM(1, 7)
    return stream.connect_timeout;
#else
    return 0;
#endif
}

//! The timeout of a stream for reading and writing in milliseconds, or 0
int stream_get_timeout([[maybe_unused]] const git_stream& stream) {
#if QORE_LIBGIT2_FROM(1, 7)
    return stream.timeout;
#else
    return 0;
#endif
}

//! Sets the error of libgit2 for the calling thread
void stream_error(const std::string& msg) {
    git_error_set_str(GIT_ERROR_NET, msg.c_str());
}

int stream_set_nonblocking(int s) {
    int flags = fcntl(s, F_GETFL, 0);
    if (flags == -1 || fcntl(s, F_SETFL, flags | O_NONBLOCK) == -1) {
        stream_error(std::string("could not set socket non-blocking: ") + strerror(errno));
        return -1;
    }
    return 0;
}

//! Connects a socket, with a timeout in milliseconds if not 0, as libgit2's own stream does
int stream_connect_address(int s, const struct addrinfo* ai, int timeout) {
    if (timeout && stream_set_nonblocking(s)) {
        return -1;
    }
    if (!connect(s, ai->ai_addr, ai->ai_addrlen)) {
        return 0;
    }
    if (errno != EINPROGRESS) {
        return -1;
    }
    struct pollfd fd = {s, POLLOUT, 0};
    int rc = poll(&fd, 1, timeout);
    if (!rc) {
        return StreamTimeout;
    }
    if (rc != 1) {
        return -1;
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err) {
        if (err) {
            errno = err;
        }
        return err == ETIMEDOUT ? StreamTimeout : -1;
    }
    return 0;
}

//! Looks the host up once, checks every address under a sandbox, and connects to a checked address
int stream_connect_intern(QoreGitSocketStream* st, ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (qore_check_cancel(xsink, "git connect")) {
        return -1;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* info = nullptr;
    int gai = getaddrinfo(st->host, st->port, &hints, &info);
    if (gai) {
        stream_error(std::string("failed to resolve address for ") + st->host + ": " + gai_strerror(gai));
        return -1;
    }
    std::unique_ptr<struct addrinfo, decltype(&freeaddrinfo)> holder(info, freeaddrinfo);

    // every address must be allowed: the connection uses the address that was checked
    if (smh) {
        for (const struct addrinfo* ai = info; ai; ai = ai->ai_next) {
            if (!smh->checkNetworkAccess(st->host, ai->ai_addr, ai->ai_addrlen, QSEC_NET_TCP, xsink)) {
                return -1;
            }
        }
    }

    const int connect_timeout = stream_get_connect_timeout(st->parent);
    int error = -1;
    for (const struct addrinfo* ai = info; ai; ai = ai->ai_next) {
        int s = q_socket_cloexec(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) {
            continue;
        }
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
        int on = 1;
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        error = stream_connect_address(s, ai, connect_timeout);
        if (!error) {
            if (stream_get_timeout(st->parent) && !connect_timeout && stream_set_nonblocking(s)) {
                close(s);
                return -1;
            }
            st->s = s;
            return 0;
        }
        int err = errno;
        close(s);
        errno = err;
        if (error == StreamTimeout) {
            break;
        }
    }
    if (error == StreamTimeout) {
        stream_error(std::string("failed to connect to ") + st->host + ": Operation timed out");
    } else {
        stream_error(std::string("failed to connect to ") + st->host + ": " + strerror(errno));
    }
    return -1;
}

int stream_connect(git_stream* stream) {
    QoreGitSocketStream* st = reinterpret_cast<QoreGitSocketStream*>(stream);
    if (stream_xsink) {
        int rc = stream_connect_intern(st, stream_xsink);
        if (rc && *stream_xsink) {
            // the caller raises the exception in the sink
            stream_error("the connection is refused");
        }
        return rc;
    }
    // a connection outside a fetch or a push: libgit2 reports the refusal
    ExceptionSink xsink;
    int rc = stream_connect_intern(st, &xsink);
    if (xsink) {
        xsink.clear();
        stream_error(std::string("the connection to ") + st->host + " is refused by the sandbox");
    }
    return rc;
}

//! Waits for the socket to be ready, with the timeout of the stream; returns 1 if ready, 0 on timeout, -1 on error
int stream_wait(QoreGitSocketStream* st, short events) {
    struct pollfd fd = {st->s, events, 0};
    return poll(&fd, 1, stream_get_timeout(st->parent));
}

//! The flags for sending: no signal if the peer has closed the connection (see also SO_NOSIGPIPE)
#ifdef MSG_NOSIGNAL
constexpr int StreamSendFlags = MSG_NOSIGNAL;
#else
constexpr int StreamSendFlags = 0;
#endif

ssize_t stream_write(git_stream* stream, const char* data, size_t len, int flags) {
    QoreGitSocketStream* st = reinterpret_cast<QoreGitSocketStream*>(stream);
    ssize_t rc = send(st->s, data, len, StreamSendFlags);
    if (rc < 0 && stream_get_timeout(st->parent) && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        int ready = stream_wait(st, POLLOUT);
        if (!ready) {
            stream_error("could not write to socket: timed out");
            return StreamTimeout;
        }
        rc = ready == 1 ? send(st->s, data, len, StreamSendFlags) : -1;
    }
    if (rc < 0) {
        stream_error(std::string("error sending data to socket: ") + strerror(errno));
        return -1;
    }
    return rc;
}

ssize_t stream_read(git_stream* stream, void* data, size_t len) {
    QoreGitSocketStream* st = reinterpret_cast<QoreGitSocketStream*>(stream);
    ssize_t rc = recv(st->s, data, len, 0);
    if (rc < 0 && stream_get_timeout(st->parent) && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        int ready = stream_wait(st, POLLIN);
        if (!ready) {
            stream_error("could not read from socket: timed out");
            return StreamTimeout;
        }
        rc = ready == 1 ? recv(st->s, data, len, 0) : -1;
    }
    if (rc < 0) {
        stream_error(std::string("error receiving data from socket: ") + strerror(errno));
        return -1;
    }
    return rc;
}

int stream_close(git_stream* stream) {
    QoreGitSocketStream* st = reinterpret_cast<QoreGitSocketStream*>(stream);
    int rc = 0;
    if (st->s >= 0) {
        rc = close(st->s);
        st->s = -1;
    }
    return rc;
}

void stream_free(git_stream* stream) {
    QoreGitSocketStream* st = reinterpret_cast<QoreGitSocketStream*>(stream);
    if (st->s >= 0) {
        close(st->s);
    }
    free(st->host);
    free(st->port);
    free(st);
}

int stream_init(git_stream** out, const char* host, const char* port) {
    QoreGitSocketStream* st = static_cast<QoreGitSocketStream*>(calloc(1, sizeof(QoreGitSocketStream)));
    if (!st) {
        git_error_set_str(GIT_ERROR_NOMEMORY, "out of memory");
        return -1;
    }
    st->s = -1;
    st->host = strdup(host);
    st->port = port ? strdup(port) : nullptr;
    if (!st->host || (port && !st->port)) {
        stream_free(&st->parent);
        git_error_set_str(GIT_ERROR_NOMEMORY, "out of memory");
        return -1;
    }
    st->parent.version = GIT_STREAM_VERSION;
#if QORE_LIBGIT2_FROM(1, 7)
    // the timeouts that libgit2 gives its own stream
    int timeout = 0;
    if (!git_libgit2_opts(GIT_OPT_GET_SERVER_TIMEOUT, &timeout)) {
        st->parent.timeout = timeout;
    }
    timeout = 0;
    if (!git_libgit2_opts(GIT_OPT_GET_SERVER_CONNECT_TIMEOUT, &timeout)) {
        st->parent.connect_timeout = timeout;
    }
#endif
    st->parent.connect = stream_connect;
    st->parent.write = stream_write;
    st->parent.read = stream_read;
    st->parent.close = stream_close;
    st->parent.free = stream_free;
    *out = &st->parent;
    return 0;
}
}

bool qore_git_stream_release_verified(int major, int minor, int rev) {
    for (const auto& r : VerifiedReleases) {
        if (r.major == major && r.minor == minor && r.rev == rev) {
            return true;
        }
    }
    return false;
}

bool qore_git_stream_register() {
    int major = 0, minor = 0, rev = 0;
    if (git_libgit2_version(&major, &minor, &rev)) {
        return false;
    }
    // the public git_stream structure that the stream fills is the one of the headers that the module was built with
    if (!qore_git_stream_release_verified(major, minor, rev) || major != QORE_LIBGIT2_MAJOR
        || minor != QORE_LIBGIT2_MINOR) {
        return false;
    }
    git_stream_registration reg;
    memset(&reg, 0, sizeof(reg));
    reg.version = GIT_STREAM_VERSION;
    reg.init = stream_init;
    if (git_stream_register(GIT_STREAM_STANDARD, &reg)) {
        return false;
    }
    stream_registered.store(true, std::memory_order_release);
    return true;
}

void qore_git_stream_unregister() {
    if (stream_registered.exchange(false, std::memory_order_acq_rel)) {
        git_stream_register(GIT_STREAM_STANDARD, nullptr);
    }
}

bool qore_git_stream_registered() {
    return stream_registered.load(std::memory_order_acquire);
}

bool qore_git_stream_used_for_ssh() {
    if (!qore_git_stream_registered()) {
        return false;
    }
    // the stream is registered only if libgit2 has the minor release of these headers
#if QORE_LIBGIT2_FROM(1, 9)
    const char* backend = git_libgit2_feature_backend(GIT_FEATURE_SSH);
    return backend && !strcmp(backend, "libssh2");
#elif QORE_LIBGIT2_FROM(1, 8)
    return false;
#else
    return true;
#endif
}

QoreGitStreamSinkHelper::QoreGitStreamSinkHelper(ExceptionSink* xsink) : prev(stream_xsink) {
    stream_xsink = xsink;
}

QoreGitStreamSinkHelper::~QoreGitStreamSinkHelper() {
    stream_xsink = prev;
}
