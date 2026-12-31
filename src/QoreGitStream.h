/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    QoreGitStream.h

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


#ifndef _QORE_GIT_STREAM_H
#define _QORE_GIT_STREAM_H

#include "git-module.h"

//! Registers the module's socket stream with libgit2 (once, at module initialization)
/** libgit2 makes the connections of every network transport (http, https over its TLS stream, git, ssh with libssh2, an
    http proxy and the hosts of redirects) with the stream registered for \c GIT_STREAM_STANDARD.  A libgit2 that
    starts the \c ssh program for SSH makes no connection for it itself (see qore_git_stream_used_for_ssh()).  The
    module's stream looks the host up once, checks every address against the network policy of the sandbox that
    governs the calling code, and connects only to a checked address; without a sandbox it connects as libgit2's own
    stream does.

    The stream is registered only when the libgit2 that is loaded is a release whose private socket stream layout was
    verified (see qore_git_stream_release_verified()) and has the major and minor version of the headers that the
    module was built with; otherwise libgit2 keeps its own stream, and network remotes are refused where the network
    is restricted (see qore_git_stream_registered()).

    @return true if the stream was registered
*/
DLLLOCAL bool qore_git_stream_register();

//! Removes the module's stream from libgit2's registry, if it was registered
DLLLOCAL void qore_git_stream_unregister();

//! Returns true if the module's stream is registered: connections use the address that was checked
DLLLOCAL bool qore_git_stream_registered();

//! Returns true if libgit2 makes the connections of its SSH transport with the registered stream
/** libgit2 can be built to start the \c ssh program instead from release 1.8 on (\c USE_SSH=exec), and says which form
    it has from release 1.9 on: false is returned for 1.8, where it is not known.
*/
DLLLOCAL bool qore_git_stream_used_for_ssh();

//! Returns true if the given libgit2 release is one whose private socket stream layout was verified
DLLLOCAL bool qore_git_stream_release_verified(int major, int minor, int rev);

//! Sets the exception sink of the calling thread for the connections that libgit2 makes in a fetch or a push
/** A connection that the sandbox refuses raises its exception in this sink; libgit2 gets an error, and the caller
    raises the exception in the sink instead of its own.  The previous sink is restored when the helper is destroyed.
*/
class QoreGitStreamSinkHelper {
public:
    DLLLOCAL QoreGitStreamSinkHelper(ExceptionSink* xsink);
    DLLLOCAL ~QoreGitStreamSinkHelper();

    QoreGitStreamSinkHelper(const QoreGitStreamSinkHelper&) = delete;
    QoreGitStreamSinkHelper& operator=(const QoreGitStreamSinkHelper&) = delete;

private:
    ExceptionSink* prev;
};

#endif
