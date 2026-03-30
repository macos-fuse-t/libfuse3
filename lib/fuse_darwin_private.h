/*
 * Darwin-specific helpers for the fuse-t libfuse3 fork.
 *
 * This header is intentionally narrow: it carries only the pieces needed for
 * the initial bootstrap/mount path and avoids pulling in the broader
 * libfuse2-era Darwin surface until it is proven necessary.
 */

#ifndef LIB_FUSE_DARWIN_PRIVATE_H_
#define LIB_FUSE_DARWIN_PRIVATE_H_

#ifdef __APPLE__

#include <DiskArbitration/DiskArbitration.h>

#ifndef FUSE_NFSSRV_PROG
#define FUSE_NFSSRV_PROG "/usr/local/bin/go-nfsv4"
#endif

const char *osxfuse_version(void);
char *fuse_resource_path(const char *path);

extern DASessionRef fuse_dasession;

#endif /* __APPLE__ */

#endif /* LIB_FUSE_DARWIN_PRIVATE_H_ */
