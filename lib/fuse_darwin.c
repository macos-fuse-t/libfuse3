/*
 * Minimal Darwin runtime helpers for the fuse-t libfuse3 fork.
 */

#undef _POSIX_C_SOURCE

#include "fuse_darwin_private.h"

#ifdef __APPLE__

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#define OSXFUSE_VERSION "1.0"
#define EXECUTABLE_PATH "@executable_path/"
#define LOADER_PATH "@loader_path/"

const char *osxfuse_version(void)
{
	return OSXFUSE_VERSION;
}

char *fuse_resource_path(const char *path)
{
	char base_path[MAXPATHLEN];
	char *relative_path = NULL;
	char *resource_path;

	if (strncmp(path, EXECUTABLE_PATH, sizeof(EXECUTABLE_PATH) - 1) == 0) {
		uint32_t executable_path_len = MAXPATHLEN;

		if (_NSGetExecutablePath(base_path, &executable_path_len) == -1)
			return NULL;

		relative_path = (char *) path + sizeof(EXECUTABLE_PATH) - 1;
	} else if (strncmp(path, LOADER_PATH, sizeof(LOADER_PATH) - 1) == 0) {
		Dl_info info;

		if (!dladdr(&fuse_resource_path, &info))
			return NULL;

		strncpy(base_path, info.dli_fname, sizeof(base_path) - 1);
		base_path[sizeof(base_path) - 1] = '\0';
		relative_path = (char *) path + sizeof(LOADER_PATH) - 1;
	}

	if (relative_path != NULL) {
		char base_path_real[MAXPATHLEN];
		char *base_dir;

		if (!realpath(base_path, base_path_real))
			return NULL;

		base_dir = dirname(base_path_real);
		if (!base_dir)
			return NULL;

		if (asprintf(&resource_path, "%s/%s", base_dir, relative_path) == -1)
			return NULL;
	} else {
		resource_path = strdup(path);
	}

	return resource_path;
}

DASessionRef fuse_dasession;

static void fuse_lib_constructor(void) __attribute__((constructor));
static void fuse_lib_destructor(void) __attribute__((destructor));

static void fuse_lib_constructor(void)
{
	fuse_dasession = DASessionCreate(NULL);
}

static void fuse_lib_destructor(void)
{
	if (fuse_dasession != NULL)
		CFRelease(fuse_dasession);
	fuse_dasession = NULL;
}

#endif /* __APPLE__ */
