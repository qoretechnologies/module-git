/* Copyright (C) 2026 Qore Technologies, s.r.o.
   SPDX-License-Identifier: MIT

   A stand-in for the host name lookup, preloaded by ConnectionAddresses.qtest.
   GIT_TEST_ANSWERS=<name>=<answer>[|<answer>...][;<name>=...]: the first lookup of a name gives the first answer, each
   later one the next, and the last one is repeated.  An answer is a list of addresses separated by commas; "-" is a
   lookup that fails, "~" an IPv6 address with a scope.  Each lookup of these names adds a line to
   GIT_TEST_LOOKUPS; a lookup of a numeric address only (AI_NUMERICHOST) is not one.
   GIT_TEST_LIBGIT2_VERSION=<major>.<minor>.<revision>: the release that git_libgit2_version() reports.
   GIT_TEST_SSH_BACKEND=<name>: what git_libgit2_feature_backend() reports for SSH (GIT_FEATURE_SSH).  */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*version_t)(int*, int*, int*);

int git_libgit2_version(int* major, int* minor, int* rev) {
    const char* env = getenv("GIT_TEST_LIBGIT2_VERSION");
    if (env && sscanf(env, "%d.%d.%d", major, minor, rev) == 3) {
        return 0;
    }
    version_t next = (version_t)dlsym(RTLD_NEXT, "git_libgit2_version");
    return next ? next(major, minor, rev) : -1;
}

typedef const char* (*backend_t)(int);

const char* git_libgit2_feature_backend(int feature) {
    const char* env = getenv("GIT_TEST_SSH_BACKEND");
    if (env && feature == 4) {
        return env;
    }
    backend_t next = (backend_t)dlsym(RTLD_NEXT, "git_libgit2_feature_backend");
    return next ? next(feature) : NULL;
}

typedef int (*lookup_t)(const char*, const char*, const struct addrinfo*, struct addrinfo**);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int counts[32];

int getaddrinfo(const char* host, const char* service, const struct addrinfo* hints, struct addrinfo** result) {
    lookup_t next = (lookup_t)dlsym(RTLD_NEXT, "getaddrinfo");
    const char* env = getenv("GIT_TEST_ANSWERS");
    /* a lookup of a numeric address only never answers a name */
    if (!host || !env || (hints && (hints->ai_flags & AI_NUMERICHOST))) {
        return next(host, service, hints, result);
    }
    char* all = strdup(env);
    char* s1;
    int i = 0;
    for (char* entry = strtok_r(all, ";", &s1); entry && i < 32; entry = strtok_r(NULL, ";", &s1), ++i) {
        char* answers = strchr(entry, '=');
        *answers++ = 0;
        if (strcmp(entry, host)) {
            continue;
        }
        pthread_mutex_lock(&lock);
        int n = counts[i]++;
        FILE* f = fopen(getenv("GIT_TEST_LOOKUPS"), "a");
        if (f) {
            fprintf(f, "%s\n", host);
            fclose(f);
        }
        pthread_mutex_unlock(&lock);
        char* s2;
        char* answer = strtok_r(answers, "|", &s2);
        for (char* a; n > 0 && (a = strtok_r(NULL, "|", &s2)); --n) {
            answer = a;
        }
        struct addrinfo* first = NULL;
        struct addrinfo** tail = &first;
        int rc = 0;
        char* s3;
        for (char* a = strtok_r(answer, ",", &s3); a && !rc; a = strtok_r(NULL, ",", &s3)) {
            if (!strcmp(a, "-")) {
                rc = EAI_AGAIN;
                break;
            }
            rc = next(strcmp(a, "~") ? a : "fe80::1", service, hints, tail);
            if (!rc && !strcmp(a, "~")) {
                ((struct sockaddr_in6*)(*tail)->ai_addr)->sin6_scope_id = 1;
            }
            while (*tail) {
                tail = &(*tail)->ai_next;
            }
        }
        free(all);
        if (rc) {
            if (first) {
                freeaddrinfo(first);
            }
            return rc;
        }
        *result = first;
        return 0;
    }
    free(all);
    return next(host, service, hints, result);
}
