#!/usr/bin/env qore
# -*- mode: qore; indent-tabs-mode: nil -*-
# Copyright (C) 2026 Qore Technologies, s.r.o.
# SPDX-License-Identifier: MIT
%modern
%prepend-module-path "${SCRIPT_DIR}/../../build"
%requires git
%requires FsUtil

# one case of ConnectionAddresses.qtest: child.q <case>; prints the result in one line

#! a TCP peer on a loopback address that counts the connections and HTTP requests that arrive
/** Modes: "http" answers each request with 404 or with the redirect given; "close" closes each connection at once;
    "ssh" sends an SSH identification and closes the connection.
*/
class Peer {
    public {
        int port;
    }

    private {
        Socket s();
        Mutex m();
        Counter done(1);
        string mode;
        *string redirect;
        int accepted = 0;
        list<string> requests = ();
        bool stopped;
    }

    constructor(string address, int port = 0, string mode = "http", *string redirect) {
        self.mode = mode;
        self.redirect = redirect;
        s.bindINET(address, port.toString(), True);
        s.listen(16);
        self.port = s.getSocketInfo().port;
        background run();
    }

    #! the connections accepted and the request lines received
    hash<auto> counts() {
        AutoLock al(m);
        return {"accepted": accepted, "requests": requests};
    }

    stop() {
        stopped = True;
        s.shutdown();
        s.close();
        done.waitForZero();
    }

    private run() {
        on_exit done.dec();
        while (!stopped) {
            Socket c;
            try {
                c = s.accept();
            } catch () {
                return;
            }
            {
                AutoLock al(m);
                ++accepted;
            }
            serve(c);
        }
    }

    private serve(Socket c) {
        on_exit c.close();
        try {
            switch (mode) {
                case "close":
                    return;
                case "ssh":
                    c.send("SSH-2.0-test\r\n");
                    return;
            }
            string head = "";
            while (!head.regex("\r\n\r\n")) {
                head += c.recv(-1, 15s);
            }
            {
                AutoLock al(m);
                requests += head.split("\r\n")[0];
            }
            if (redirect && requests.size() == 1) {
                c.send("HTTP/1.1 302 Found\r\nLocation: " + redirect + "\r\nContent-Length: 0\r\n"
                    "Connection: close\r\n\r\n");
            } else {
                c.send("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            }
        } catch () {
        }
    }
}

#! runs code with the given sandbox
auto sub in_sandbox(*SandboxManager sm, code c) {
    if (!sm) {
        return c();
    }
    Program p(PO_NEW_STYLE);
    p.setSandboxManager(sm);
    p.parse("auto sub run(code c) { return c(); }", "sandbox");
    return p.callFunction("run", c);
}

#! a policy that allows everything but the given range
SandboxManager sub policy(*string denied) {
    SandboxManager sm();
    sm.setNetworkDefaultPolicy(True);
    sm.setFilesystemDefaultPolicy(True);
    if (denied) {
        sm.addNetworkDeniedIPRange(denied);
    }
    return sm;
}

#! runs code; returns the error code of its exception, or "none"
hash<auto> sub try_run(*SandboxManager sm, code c) {
    try {
        in_sandbox(sm, c);
        return {"err": "none"};
    } catch (hash<ExceptionInfo> ex) {
        return {"err": ex.err, "desc": ex.desc};
    }
}

#! a repository with a remote
Git::GitRepository sub repo(string url, *hash<string, string> config) {
    Git::GitRepository r = Git::GitRepository::createVirtual();
    map r.configSet($1.key, $1.value), config.pairIterator();
    r.addRemote("origin", url);
    return r;
}

#! fetches from the URL in the sandbox; returns the error and the connections of the peers
hash<auto> sub fetch(*SandboxManager sm, string url, list<Peer> peers, *hash<string, string> config) {
    Git::GitRepository r = repo(url, config);
    hash<auto> res = try_run(sm, sub () { r.fetch(); });
    return {"err": res.err, "accepted": map $1.counts().accepted, peers};
}

hash<auto> sub run_case(string name) {
    switch (name) {
        # the name has another address at the second lookup: each transport connects to the address that was checked
        case "transports": {
            hash<auto> result = {};
            foreach list<auto> t in ((
                    ("http", "http", "http://http.test:%d/x.git"),
                    ("https", "close", "https://https.test:%d/x.git"),
                    ("git", "close", "git://git.test:%d/x.git"),
                    ("ssh", "ssh", "ssh://ssh.test:%d/x.git"),
                )) {
                Peer p1("127.0.0.1", 0, t[1]);
                on_exit p1.stop();
                Peer p3("127.0.0.3", p1.port, t[1]);
                on_exit p3.stop();
                hash<auto> r = fetch(policy("127.0.0.3/32"), sprintf(t[2], p1.port), (p1, p3));
                result{t[0]} = {"denied": r.err == "NETWORK-ACCESS-DENIED", "accepted": r.accepted};
            }
            return result;
        }

        # a push and connectRemote() use the address that was checked
        case "push": {
            Peer p1("127.0.0.1");
            on_exit p1.stop();
            Peer p3("127.0.0.3", p1.port);
            on_exit p3.stop();
            Git::GitRepository r = repo("http://change.test:" + p1.port + "/x.git");
            hash<auto> pushed = try_run(policy("127.0.0.3/32"), sub () {
                r.push("origin", "refs/heads/a:refs/heads/a");
            });
            hash<auto> push_counts = {"p1": p1.counts().accepted, "p3": p3.counts().accepted};
            hash<auto> connect = try_run(policy("127.0.0.3/32"), sub () {
                Git::GitRepository::connectRemote("http://second.test:" + p1.port + "/x.git");
            });
            # a refusal of the stream is raised by push()
            Git::GitRepository r2 = repo("http://mixed.test:" + p1.port + "/x.git");
            hash<auto> refused = try_run(policy("127.0.0.3/32"), sub () {
                r2.push("origin", "refs/heads/a:refs/heads/a");
            });
            return {"push": pushed.err == "NETWORK-ACCESS-DENIED", "push_accepted": push_counts,
                "push_refused": refused.err,
                "connect": connect.err == "NETWORK-ACCESS-DENIED",
                "connect_accepted": {"p1": p1.counts().accepted, "p3": p3.counts().accepted}};
        }

        # one denied address of a name refuses the connection
        case "one-denied": {
            Peer p1("127.0.0.1");
            on_exit p1.stop();
            Peer p3("127.0.0.3", p1.port);
            on_exit p3.stop();
            return fetch(policy("127.0.0.3/32"), "http://mixed.test:" + p1.port + "/x.git", (p1, p3));
        }

        # a host name rule: the connection to the name is allowed, the address alone is not
        case "name-allowed": {
            Peer p1("127.0.0.1");
            on_exit p1.stop();
            SandboxManager sm();
            sm.setNetworkDefaultPolicy(False);
            sm.setFilesystemDefaultPolicy(True);
            sm.addNetworkAllowedHost("same.test");
            hash<auto> by_name = fetch(sm, "http://same.test:" + p1.port + "/x.git", (p1,));
            hash<auto> literal = fetch(sm, "http://127.0.0.1:" + p1.port + "/x.git", (p1,));
            return {"name": by_name.err == "NETWORK-ACCESS-DENIED", "literal": literal.err,
                "accepted": p1.counts().accepted};
        }

        # a redirect to a host that the sandbox denies is refused, one to an allowed host is followed
        case "redirect": {
            Peer p3("127.0.0.3");
            on_exit p3.stop();
            Peer p1("127.0.0.1", 0, "http", "http://deny.test:" + p3.port + "/y.git/info/refs?service=git-upload-pack");
            on_exit p1.stop();
            hash<auto> denied = fetch(policy("127.0.0.3/32"), "http://same.test:" + p1.port + "/x.git", (p1, p3));
            Peer p2("127.0.0.1", 0);
            on_exit p2.stop();
            Peer p4("127.0.0.1", 0, "http", "http://same.test:" + p2.port + "/y.git/info/refs?service=git-upload-pack");
            on_exit p4.stop();
            hash<auto> allowed = fetch(policy("127.0.0.3/32"), "http://same.test:" + p4.port + "/x.git", (p4, p2));
            return {"denied": denied, "allowed": allowed.accepted};
        }

        # a proxy in the repository's configuration is not used
        case "proxy": {
            Peer p1("127.0.0.1");
            on_exit p1.stop();
            Peer px("127.0.0.3");
            on_exit px.stop();
            string url = "http://same.test:" + p1.port + "/x.git";
            hash<string, string> config = {"http.proxy": "http://127.0.0.3:" + px.port};
            hash<auto> r = fetch(policy("127.0.0.3/32"), url, (p1, px), config);
            Git::GitRepository r2 = repo(url, config);
            hash<auto> pushed = try_run(policy("127.0.0.3/32"), sub () {
                r2.push("origin", "refs/heads/a:refs/heads/a");
            });
            # code without a sandbox does not use it, either
            hash<auto> trusted = fetch(NOTHING, url, (p1, px), config);
            hash<auto> result = {"denied": r.err == "NETWORK-ACCESS-DENIED", "accepted": r.accepted,
                "push_denied": pushed.err == "NETWORK-ACCESS-DENIED", "all": trusted.accepted};
            # libgit2 opens a connection to the proxy only for https
            Peer p2("127.0.0.1", 0, "close");
            on_exit p2.stop();
            url = "https://same.test:" + p2.port + "/x.git";
            foreach *SandboxManager sm in ((policy("127.0.0.3/32"), NOTHING)) {
                string key = sm ? "https" : "https_all";
                Git::GitRepository r3 = repo(url, config);
                hash<auto> fetched = try_run(sm, sub () { r3.fetch(); });
                hash<auto> count = {"fetch": (p2.counts().accepted, px.counts().accepted)};
                pushed = try_run(sm, sub () { r3.push("origin", "refs/heads/a:refs/heads/a"); });
                result{key} = count + {
                    "push": (p2.counts().accepted, px.counts().accepted),
                    "denied": fetched.err == "NETWORK-ACCESS-DENIED" || pushed.err == "NETWORK-ACCESS-DENIED",
                };
            }
            return result;
        }

        # without a sandbox, with one that restricts nothing, with one that denies only binding, and in a capability
        case "unrestricted": {
            hash<auto> result = {};
            SandboxManager open = policy();
            SandboxManager bind_denied = policy();
            if (bind_denied.hasCallableMethod("setNetworkBindDefaultPolicy")) {
                call_object_method(bind_denied, "setNetworkBindDefaultPolicy", False);
            }
            code capability = SandboxManager::createSystemPolicyCall(sub (Git::GitRepository r) { r.fetch(); });
            foreach list<auto> t in ((
                    ("none", NOTHING, NOTHING),
                    ("open", open, NOTHING),
                    ("bind denied", bind_denied, NOTHING),
                    ("capability", policy("127.0.0.0/8"), capability),
                )) {
                Peer p1("127.0.0.1");
                on_exit p1.stop();
                Git::GitRepository r = repo("http://same.test:" + p1.port + "/x.git");
                code c = t[2] ? sub () { t[2](r); } : sub () { r.fetch(); };
                hash<auto> res = try_run(t[1], c);
                result{t[0]} = {"denied": res.err == "NETWORK-ACCESS-DENIED", "requests": p1.counts().requests.size()};
            }
            return result;
        }

        # a libgit2 release whose socket stream was not verified: network remotes are refused where the network is
        # restricted, local ones are checked as before
        case "fallback": {
            Peer p1("127.0.0.1");
            on_exit p1.stop();
            hash<auto> result = {};
            foreach string url in ("http://same.test:" + p1.port + "/x.git", "ssh://same.test:" + p1.port + "/x.git",
                    "git://same.test:" + p1.port + "/x.git", "https://same.test:" + p1.port + "/x.git",
                    "same.test:x.git") {
                hash<auto> r = try_run(policy("10.0.0.0/8"), sub () { repo(url).fetch(); });
                result{replace(url, p1.port.toString(), "P")} = r.err == "NETWORK-ACCESS-DENIED"
                    && (r.desc ?? "").find("refused where the network is restricted with libgit2 "
                    + ENV.GIT_TEST_LIBGIT2_VERSION) >= 0;
            }
            result.accepted = p1.counts().accepted;
            # a sandbox that restricts nothing connects
            hash<auto> open = try_run(policy(), sub () { repo("http://same.test:" + p1.port + "/x.git").fetch(); });
            result.open = {"denied": open.err == "NETWORK-ACCESS-DENIED", "requests": p1.counts().requests.size()};
            # a local repository is checked against the filesystem policy as before
            string dir = make_tmp_dir("git-fallback");
            on_exit remove_tree(dir);
            Git::GitRepository::init(dir + "/src");
            hash<auto> local = try_run(policy("10.0.0.0/8"), sub () { repo("file://" + dir + "/src").fetch(); });
            result.local = local.err;
            return result;
        }

        # a libgit2 that starts the ssh program: only its SSH remotes are refused where the network is restricted, also
        # if the address is allowed
        case "ssh-program": {
            Peer p1("127.0.0.1");
            on_exit p1.stop();
            hash<auto> result = {};
            foreach string url in ("ssh://same.test:" + p1.port + "/x.git", "same.test:x.git",
                    "SSH+git://same.test:" + p1.port + "/x.git") {
                hash<auto> r = try_run(policy("127.0.0.3/32"), sub () { repo(url).fetch(); });
                result{replace(url, p1.port.toString(), "P")} = r.err == "NETWORK-ACCESS-DENIED"
                    && (r.desc ?? "").find("connections over SSH are refused") >= 0;
            }
            result.accepted = p1.counts().accepted;
            hash<auto> http = try_run(policy("127.0.0.3/32"),
                sub () { repo("http://same.test:" + p1.port + "/x.git").fetch(); });
            result.http = {"denied": http.err == "NETWORK-ACCESS-DENIED", "requests": p1.counts().requests.size()};
            # not refused by the module where the network is not restricted
            hash<auto> open = try_run(policy(), sub () { repo("ssh://same.test:" + p1.port + "/x.git").fetch(); });
            result.open = open.err == "NETWORK-ACCESS-DENIED";
            return result;
        }
    }
    throw "CASE", name;
}

try {
    printf("RESULT %y\n", run_case(ARGV[0]));
} catch (hash<ExceptionInfo> ex) {
    printf("ERROR %s: %s (line %d)\n", ex.err, ex.desc, ex.line);
    # the peers may still be running
    exit(1);
}
