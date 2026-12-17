// SPDX-License-Identifier: GPL-2.0-or-later
//
// Package-backed file reads for the segfile layer (nps5_segfile.h, manifest format "nps5pkgref/1"). The bytes come
// from the separate program nps5-pkgfsd (its own repository, GPL-3.0; it is not part of this repository and nothing of
// it is linked or copied here). We only talk to it over a pipe pair: protocol v1, one request line, one reply line,
// then for `read` exactly <n> raw bytes.
//
// Setting (all environment, read once; nothing happens unless both of the first two are set):
//   NPS5_PKG=<package file>          the debug package to serve
//   NPS5_PKGFSD=<helper binary>      started lazily as `<helper> serve <pkg> [--cache-dir D] [--cache-mib N]` with
//                                    posix_spawn: only stdin/stdout/stderr are inherited, empty signal mask, default
//                                    signal actions; it exits on stdin EOF, so it ends with the game (also SIGKILL)
//   NPS5_PKGFSD_PROCS=<n>            helper processes for concurrent readers (default 2, max 8; the next one starts
//                                    only when the ones before are busy)
//   NPS5_PKGFSD_TIMEOUT_SEC=<s>      a reply that does not come within s seconds (default 30, 0 = wait forever) is
//                                    EIO; the helper is killed and restarted like a dead one
//   NPS5_PKG_CACHE_DIR, NPS5_PKG_CACHE_MIB   passed on as --cache-dir / --cache-mib (default 32: a helper is about
//                                    160 MiB + cache + 40 MiB, so the default pool of 2 stays under 512 MiB)
// Failures: an `err` reply is EIO for that read (the helper stays). A helper found dead before it saw a request is
// restarted and the request repeated once (transparent); one that dies or hangs while answering makes that read EIO
// and is restarted on the next request. One restart per helper; a second failure is final for it (the others go on).
// File ids are the client's own: every helper process learns its id for a file with `open` on first use (also after
// a restart), nothing assumes the ids of another process. No lock is held while bytes are copied to the caller.
#ifndef NPS5_PKGREF_H
#define NPS5_PKGREF_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1 when NPS5_PKG and NPS5_PKGFSD are both set and non-empty.
int nps5_pkgref_enabled(void);

// 1 when NPS5_PKGFSD is set and non-empty: a stub that names its own image ("pkg" key of the manifest, e.g. a content
// add-on served at /addcont<N>) needs only the helper, not NPS5_PKG.
int nps5_pkgref_helper_set(void);

// Opens <pkg_path> (the path inside the package, as the helper's `list` prints it) and checks that its size is
// <want_size>. Returns the file id (>= 0; the same id for the same path), or -1 (logged) when the helper cannot be
// started, does not know the file or reports another size, or the path cannot be sent on one protocol line (control
// characters, blanks at either end).
int nps5_pkgref_open(const char *pkg_path, uint64_t want_size);

// The same for a file of ANOTHER image (a package or a decrypted UFS2 .ffpkg, found by its magic bytes by the helper):
// <image> is its path on this machine (absolute; NULL or "" = the NPS5_PKG one, exactly nps5_pkgref_open). Each extra
// image gets its own helper process (one, started on first use; at most 8 images); needs only NPS5_PKGFSD. The same
// (image, path) gives the same id.
int nps5_pkgref_open_image(const char *image, const char *pkg_path, uint64_t want_size);

// One round trip: up to min(n, helper max_read) bytes at <off> of file <id> into <buf>. The payload lands in a private
// buffer and is copied to <buf> with user-mode stores after every lock is released (<buf> may be guest memory under
// the GPU write watch). Bytes read (fewer at the end of the file), 0 at/after the end or for n == 0, -1 with errno EIO.
ssize_t nps5_pkgref_read(int id, void *buf, size_t n, uint64_t off);

// Ends the helpers (closes the pipes, reaps them) and forgets all state; reads the environment again (tests; not while
// reads are in flight). At exit only the pipes are closed (no wait, nothing freed).
void nps5_pkgref_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
