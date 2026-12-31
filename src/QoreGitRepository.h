/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    QoreGitRepository.h

    Qore Git Module - C++ wrapper for git_repository (dual-mode: disk + in-memory)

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

#ifndef _QORE_GIT_REPOSITORY_H
#define _QORE_GIT_REPOSITORY_H

#include "git-module.h"

#include <git2/sys/repository.h>

#include <ftw.h>

#include <map>
#include <string>
#include <vector>

//! Private data holder for GitRepository — supports disk-backed and in-memory modes
class QoreGitRepository : public AbstractPrivateData {
private:
    git_repository* m_repo = nullptr;
    git_index* m_index = nullptr;     // in-memory index for virtual mode
    std::string m_path;               // repo path (disk mode) or temp bare repo path (after migration)
    bool m_virtual = false;           // true = virtual mode (in-memory working tree semantics)
    bool m_in_memory = false;         // true = object store is purely in-memory (no disk repo at all)
    bool m_tempdir_created = false;   // true = m_path is a temp dir we created and must remove
    mutable QoreThreadLock m_lock;

    // Virtual working tree: maps path -> blob OID
    std::map<std::string, git_oid> m_virtual_tree;

    // In-memory git config (used only in pure in-memory mode, before any migration)
    std::map<std::string, std::string> m_mem_config;
    // the repository was opened by sandboxed code: only its own configuration file is used
    bool m_own_config = false;

    DLLLOCAL QoreGitRepository(const QoreGitRepository&) = delete;
    DLLLOCAL QoreGitRepository& operator=(const QoreGitRepository&) = delete;

    //! Builds a tree from the virtual tree map, handling nested directories
    DLLLOCAL int buildTreeFromVirtualTree(git_oid* tree_oid, ExceptionSink* xsink);

    //! Checks the file-system policy of the caller before the repository is written
    /** All access modes are needed on the working tree, the git directory and the common directory, which can be in
        different places. m_lock must be held.

        @return true if the operation is permitted, false with an exception raised otherwise
    */
    DLLLOCAL bool checkWriteAccess(ExceptionSink* xsink);

    //! Checks the file-system policy for the files of the working tree that a checkout of a commit changes
    /** @param err the exception code for an error of libgit2
    */
    DLLLOCAL bool checkTreeChangeAccess(git_commit* target, const char* err, ExceptionSink* xsink);

    //! Checks the file-system policy for the files of the working tree that applying the newest stash changes
    DLLLOCAL bool checkStashAccess(ExceptionSink* xsink);

    //! Checks the file-system policy for the files of a difference
    DLLLOCAL bool checkDiffAccess(QoreSandboxManager* sm, git_diff* diff, ExceptionSink* xsink);

    //! Populates m_virtual_tree from a git_tree (recursive)
    DLLLOCAL int populateVirtualTreeFromGitTree(const git_tree* tree, const std::string& prefix,
                                                ExceptionSink* xsink);

    //! Migrates a pure in-memory repository to a disk-backed temporary bare repo
    /** Required before fetch/push: libgit2's smart-transport pack negotiation needs
        writepack support, which only the disk-backed ODB provides. All objects,
        refs, HEAD and config are copied to the new repo. m_lock must be held.
    */
    DLLLOCAL int migrateToDisk(ExceptionSink* xsink);

    //! If user.name and user.email are configured, replaces *sig with a signature using them
    DLLLOCAL void overrideSignatureFromConfig(git_signature*& sig);

    //! nftw callback for recursive directory removal
    static int removePath(const char* path, const struct stat* sb, int typeflag, struct FTW* ftwbuf) {
        return ::remove(path);
    }

    //! Gives a repository the configuration of its own file only
    /** For a repository that sandboxed code opens: without the files of the user and of the host

        @return 0 for OK, -1 with an exception raised
    */
    DLLLOCAL int setOwnConfig(git_repository* repo, ExceptionSink* xsink);

    //! Opens the object database, which reads the alternates; they are not read again later
    /** Called when the alternates have been checked: libgit2 would open it at its first use

        @return 0 for OK, -1 with an exception raised
    */
    DLLLOCAL int openObjects(ExceptionSink* xsink);

    //! Checks what can change in an open repository at any time; m_lock must be held
    /** For each call of sandboxed code, also with a repository that it was lent: the configuration files and the
        alternates are asked for at the policy of the caller

        @return true if the repository can be used, false with an exception raised otherwise
    */
    DLLLOCAL bool checkCallAccess(ExceptionSink* xsink);

    //! Checks the configuration of a repository that sandboxed code opened: it must not include other files
    /** @param sm the policy of the caller, if there is one

        @return true if it can be used, false with an exception raised otherwise
    */
    DLLLOCAL bool checkOwnConfig(QoreSandboxManager* sm, ExceptionSink* xsink);

    //! Checks the files with patterns that the configuration of the repository names against the policy
    /** @return true if they can be read, false with an exception raised otherwise
    */
    DLLLOCAL bool checkPatternFiles(QoreSandboxManager* sm, ExceptionSink* xsink);

    //! Checks that the repo is open and that its configuration can be used
    DLLLOCAL bool checkRepo(ExceptionSink* xsink) {
        if (!m_repo) {
            xsink->raiseException("GIT-REPOSITORY-ERROR", "repository has been closed");
            return false;
        }
        return checkCallAccess(xsink);
    }

protected:
    DLLLOCAL virtual ~QoreGitRepository() {
        if (m_index) {
            git_index_free(m_index);
            m_index = nullptr;
        }
        if (m_repo) {
            git_repository_free(m_repo);
            m_repo = nullptr;
        }
        // Only remove a temp directory that we created ourselves (never a
        // user-supplied repository path)
        if (m_tempdir_created && !m_path.empty()) {
            nftw(m_path.c_str(), removePath, 64, FTW_DEPTH | FTW_PHYS);
            qore_git_unregister_tempdir(m_path);
        }
    }

public:
    //! Opens an existing disk-backed repository
    DLLLOCAL QoreGitRepository(const char* path, ExceptionSink* xsink);

    //! Initializes a new disk-backed repository
    DLLLOCAL QoreGitRepository(const char* path, bool bare, ExceptionSink* xsink);

    //! Creates an in-memory virtual repository
    DLLLOCAL QoreGitRepository(bool virtual_mode, ExceptionSink* xsink);

    // --- Info Methods ---
    DLLLOCAL QoreStringNode* getPath(ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* getWorkdir(ExceptionSink* xsink);
    DLLLOCAL bool isBare(ExceptionSink* xsink);
    DLLLOCAL bool isEmpty(ExceptionSink* xsink);
    DLLLOCAL bool isVirtual() const { return m_virtual; }

    // --- Disk-Mode Index Operations ---
    DLLLOCAL int addToIndex(const char* path, ExceptionSink* xsink);
    DLLLOCAL int removeFromIndex(const char* path, ExceptionSink* xsink);

    // --- Virtual Filesystem API (works in both modes) ---
    DLLLOCAL BinaryNode* readFile(const char* path, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* readFileString(const char* path, const char* encoding,
                                             ExceptionSink* xsink);
    DLLLOCAL int writeFile(const char* path, const void* data, size_t len, ExceptionSink* xsink);
    DLLLOCAL int writeFileString(const char* path, const char* content, size_t len,
                                  ExceptionSink* xsink);
    DLLLOCAL int deleteFile(const char* path, ExceptionSink* xsink);
    DLLLOCAL bool fileExists(const char* path, ExceptionSink* xsink);
    DLLLOCAL QoreListNode* listFiles(const char* glob, bool recursive, ExceptionSink* xsink);

    // --- Commit Operations ---
    DLLLOCAL QoreStringNode* commit(const char* message, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* headCommitId(ExceptionSink* xsink);

    // --- Status ---
    DLLLOCAL QoreHashNode* getStatus(ExceptionSink* xsink);

    // --- Config ---
    DLLLOCAL int configSet(const char* key, const char* value, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* configGet(const char* key, ExceptionSink* xsink);

    // --- Branch Operations ---
    DLLLOCAL int createBranch(const char* name, const char* from_ref, ExceptionSink* xsink);
    DLLLOCAL int deleteBranch(const char* name, ExceptionSink* xsink);
    DLLLOCAL int checkout(const char* ref, ExceptionSink* xsink);
    DLLLOCAL QoreListNode* listBranches(bool remote, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* currentBranch(ExceptionSink* xsink);

    // --- Diff & Log Operations ---
    DLLLOCAL QoreListNode* diff(const char* from_ref, const char* to_ref, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* diffPatch(const char* from_ref, const char* to_ref, ExceptionSink* xsink);
    DLLLOCAL QoreListNode* log(int max_count, const char* path, ExceptionSink* xsink);

    // --- Tag Operations ---
    DLLLOCAL int createTag(const char* name, const char* message, const char* target_ref,
                           ExceptionSink* xsink);
    DLLLOCAL int deleteTag(const char* name, ExceptionSink* xsink);
    DLLLOCAL QoreListNode* listTags(ExceptionSink* xsink);

    // --- Remote / Network Operations ---
    DLLLOCAL int addRemote(const char* name, const char* url, ExceptionSink* xsink);
    DLLLOCAL int removeRemote(const char* name, ExceptionSink* xsink);
    DLLLOCAL int fetch(const char* remote_name, ExceptionSink* xsink);
    DLLLOCAL int push(const char* remote_name, const char* refspec, ExceptionSink* xsink);

    // --- Additional Query Methods ---
    DLLLOCAL QoreHashNode* lookupCommit(const char* ref, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* getState(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* diffStats(const char* from_ref, const char* to_ref, ExceptionSink* xsink);
    DLLLOCAL QoreListNode* blame(const char* path, const QoreHashNode* opts, ExceptionSink* xsink);

    // --- Stash Operations (disk mode only) ---
    DLLLOCAL QoreStringNode* stash(const char* message, ExceptionSink* xsink);
    DLLLOCAL int stashPop(ExceptionSink* xsink);
    DLLLOCAL QoreListNode* stashList(ExceptionSink* xsink);

    // --- Convenience Factory ---
    DLLLOCAL static QoreObject* connectRemote(const char* url, const QoreHashNode* opts,
                                               ExceptionSink* xsink);

    // --- Merge & Pull Operations ---
    DLLLOCAL QoreHashNode* merge(const char* ref, const QoreHashNode* opts, ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* pull(const char* remote_name, const QoreHashNode* opts, ExceptionSink* xsink);

    // --- Access to internals (for child classes) ---
    DLLLOCAL git_repository* getRepo() const { return m_repo; }
    DLLLOCAL QoreThreadLock& getLock() const { return m_lock; }

private:
    //! Internal struct for collected conflict info during merge
    struct MergeConflictInfo {
        std::string path;
        git_oid ancestor_oid;
        git_oid ours_oid;
        git_oid theirs_oid;
        bool has_ancestor = false;
        bool has_ours = false;
        bool has_theirs = false;
    };

    //! Read blob content by OID; returns nullptr if OID is null/zero
    DLLLOCAL BinaryNode* lookupBlobContent(const git_oid* oid, bool has_oid, ExceptionSink* xsink);

    //! Build commit info hash (id, message, summary, author_name, author_email, author_when)
    DLLLOCAL QoreHashNode* buildCommitInfoHash(git_commit* commit, ExceptionSink* xsink);

    //! Build a GitMergeConflict hash from collected info + commits
    DLLLOCAL QoreHashNode* buildConflictHash(const MergeConflictInfo& info,
                                              git_commit* our_commit, git_commit* their_commit,
                                              ExceptionSink* xsink);

    //! Write resolved content into the merge index, replacing the conflict entry
    DLLLOCAL int applyResolvedContent(const char* path, const void* data, size_t len,
                                       git_index* merge_index, ExceptionSink* xsink);

    //! Create a merge commit with two parents; updates HEAD and virtual tree
    DLLLOCAL QoreStringNode* createMergeCommit(const char* message,
                                                git_commit* our_commit, git_commit* their_commit,
                                                git_index* merge_index, ExceptionSink* xsink);

    //! Populate m_virtual_tree from a git_index (for post-merge)
    DLLLOCAL int populateVirtualTreeFromIndex(git_index* index, ExceptionSink* xsink);
};

#endif // _QORE_GIT_REPOSITORY_H
