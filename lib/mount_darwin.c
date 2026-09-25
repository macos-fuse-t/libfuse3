/*
 * Darwin mount/bootstrap path for the fuse-t libfuse3 fork.
 *
 * This is intentionally scoped to the initial bring-up path:
 * - preserve the existing go-nfsv4 launch contract
 * - use libfuse3 custom I/O instead of reviving fuse_chan transport
 * - keep protocol behavior identical to the current libfuse2-based client
 */

#include "fuse_config.h"
#include "fuse_i.h"
#include "fuse_kernel.h"
#include "fuse_misc.h"
#include "fuse_opt.h"
#include "fuse_darwin_private.h"

#ifdef __APPLE__

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int quiet_mode;
static int debug_mode;

/*
 * Per-session (per-fd) mount bookkeeping. cpid/monitor_fd/
 * mount_wait_thread were file-scope globals, so mounting a second session
 * clobbered the first session's helper/monitor record, and unmounting one
 * mount could close another mount's monitor fd or reap its helper.
 */
struct darwin_mount_state {
	int fd;
	pid_t cpid;
	int monitor_fd;
	pthread_t wait_thread;
	int have_wait_thread;
	struct darwin_mount_state *next;
};

static pthread_mutex_t darwin_mounts_lock = PTHREAD_MUTEX_INITIALIZER;
static struct darwin_mount_state *darwin_mounts;

static struct darwin_mount_state *darwin_mount_new(void)
{
	struct darwin_mount_state *ms = calloc(1, sizeof(*ms));

	if (ms != NULL) {
		ms->fd = -1;
		ms->cpid = -1;
		ms->monitor_fd = -1;
	}
	return ms;
}

static void darwin_mount_register(struct darwin_mount_state *ms, int fd)
{
	ms->fd = fd;
	pthread_mutex_lock(&darwin_mounts_lock);
	ms->next = darwin_mounts;
	darwin_mounts = ms;
	pthread_mutex_unlock(&darwin_mounts_lock);
}

static struct darwin_mount_state *darwin_mount_find_fd(int fd)
{
	struct darwin_mount_state *ms;

	pthread_mutex_lock(&darwin_mounts_lock);
	for (ms = darwin_mounts; ms != NULL; ms = ms->next) {
		if (ms->fd == fd) {
			pthread_mutex_unlock(&darwin_mounts_lock);
			return ms;
		}
	}
	pthread_mutex_unlock(&darwin_mounts_lock);
	return NULL;
}

static void darwin_mount_drop_fd(int fd)
{
	struct darwin_mount_state **pp;

	pthread_mutex_lock(&darwin_mounts_lock);
	for (pp = &darwin_mounts; *pp != NULL; pp = &(*pp)->next) {
		if ((*pp)->fd == fd) {
			struct darwin_mount_state *dead = *pp;

			*pp = dead->next;
			pthread_mutex_unlock(&darwin_mounts_lock);
			free(dead);
			return;
		}
	}
	pthread_mutex_unlock(&darwin_mounts_lock);
}

/*
 * Per-session (per-fd) stream locks. These used to be file-scope
 * global mutexes, which meant a second session's receive loop blocked behind
 * the first session's blocking recv() forever (and vice versa). The registry
 * is keyed by the session's comm fd; entries are dropped on unmount.
 */
struct darwin_stream_locks {
	int fd;
	pthread_mutex_t read_lock;
	pthread_mutex_t write_lock;
	struct darwin_stream_locks *next;
};

static pthread_mutex_t darwin_streams_lock = PTHREAD_MUTEX_INITIALIZER;
static struct darwin_stream_locks *darwin_streams;

static struct darwin_stream_locks *darwin_locks_for_fd(int fd)
{
	struct darwin_stream_locks *locks;

	pthread_mutex_lock(&darwin_streams_lock);
	for (locks = darwin_streams; locks != NULL; locks = locks->next) {
		if (locks->fd == fd) {
			pthread_mutex_unlock(&darwin_streams_lock);
			return locks;
		}
	}
	locks = calloc(1, sizeof(*locks));
	if (locks != NULL) {
		locks->fd = fd;
		pthread_mutex_init(&locks->read_lock, NULL);
		pthread_mutex_init(&locks->write_lock, NULL);
		locks->next = darwin_streams;
		darwin_streams = locks;
	}
	pthread_mutex_unlock(&darwin_streams_lock);
	return locks;
}

static void darwin_locks_drop_fd(int fd)
{
	struct darwin_stream_locks **pp;

	pthread_mutex_lock(&darwin_streams_lock);
	for (pp = &darwin_streams; *pp != NULL; pp = &(*pp)->next) {
		if ((*pp)->fd == fd) {
			struct darwin_stream_locks *dead = *pp;

			*pp = dead->next;
			pthread_mutex_unlock(&darwin_streams_lock);
			pthread_mutex_destroy(&dead->read_lock);
			pthread_mutex_destroy(&dead->write_lock);
			free(dead);
			return;
		}
	}
	pthread_mutex_unlock(&darwin_streams_lock);
}

static void fuse_darwin_unlock_mutex(void *arg)
{
	pthread_mutex_unlock((pthread_mutex_t *) arg);
}

enum {
	KEY_ALLOW_ROOT,
	KEY_AUTO_CACHE,
	KEY_DIO,
	KEY_HELP,
	KEY_IGNORED,
	KEY_KERN,
	KEY_QUIET,
	KEY_RO,
	KEY_VERSION,
	KEY_DEBUG,
	KEY_NONAMEDATTR,
	KEY_NOATTRCACHE,
	KEY_NOBROWSE,
	KEY_NOATIME,
	KEY_NOMTIME,
	KEY_NFC,
	KEY_NAMEDATTR,
};

struct mount_opts {
	int allow_other;
	int allow_root;
	int ishelp;
	char *kernel_opts;
	char *modules;
	char *volicon;
	char *volname;
	char *listen_addr;
	int read_only;
	int nonamedattr;
	int namedattr;
	int noattrcache;
	int rwsize;
	int nobrowse;
	int nfc;
	int noatime;
	int nomtime;
	int attrcache_tm;
	char *location;
	char *backend;
};

static const struct fuse_opt fuse_mount_opts[] = {
	{ "allow_other", offsetof(struct mount_opts, allow_other), 1 },
	{ "allow_root", offsetof(struct mount_opts, allow_root), 1 },
	{ "modules=%s", offsetof(struct mount_opts, modules), 0 },
	{ "volname=%s", offsetof(struct mount_opts, volname), 0 },
	{ "location=%s", offsetof(struct mount_opts, location), 0 },
	FUSE_OPT_KEY("allow_root", KEY_ALLOW_ROOT),
	FUSE_OPT_KEY("auto_cache", KEY_AUTO_CACHE),
	FUSE_OPT_KEY("-r", KEY_RO),
	FUSE_OPT_KEY("-h", KEY_HELP),
	FUSE_OPT_KEY("--help", KEY_HELP),
	FUSE_OPT_KEY("-V", KEY_VERSION),
	FUSE_OPT_KEY("--version", KEY_VERSION),
	FUSE_OPT_KEY("dev", KEY_KERN),
	FUSE_OPT_KEY("async", KEY_KERN),
	FUSE_OPT_KEY("atime", KEY_KERN),
	FUSE_OPT_KEY("exec", KEY_KERN),
	FUSE_OPT_KEY("suid", KEY_KERN),
	FUSE_OPT_KEY("symfollow", KEY_KERN),
	FUSE_OPT_KEY("rdonly", KEY_KERN),
	FUSE_OPT_KEY("sync", KEY_KERN),
	FUSE_OPT_KEY("union", KEY_KERN),
	FUSE_OPT_KEY("userquota", KEY_KERN),
	FUSE_OPT_KEY("groupquota", KEY_KERN),
	FUSE_OPT_KEY("clusterr", KEY_KERN),
	FUSE_OPT_KEY("clusterw", KEY_KERN),
	FUSE_OPT_KEY("suiddir", KEY_KERN),
	FUSE_OPT_KEY("snapshot", KEY_KERN),
	FUSE_OPT_KEY("multilabel", KEY_KERN),
	FUSE_OPT_KEY("acls", KEY_KERN),
	FUSE_OPT_KEY("force", KEY_KERN),
	FUSE_OPT_KEY("update", KEY_KERN),
	FUSE_OPT_KEY("ro", KEY_RO),
	FUSE_OPT_KEY("rw", KEY_KERN),
	FUSE_OPT_KEY("auto", KEY_KERN),
	FUSE_OPT_KEY("allow_other", KEY_KERN),
	FUSE_OPT_KEY("default_permissions", KEY_KERN),
	FUSE_OPT_KEY("private", KEY_KERN),
	FUSE_OPT_KEY("neglect_shares", KEY_KERN),
	FUSE_OPT_KEY("push_symlinks_in", KEY_KERN),
	FUSE_OPT_KEY("nodev", KEY_KERN),
	FUSE_OPT_KEY("noasync", KEY_KERN),
	FUSE_OPT_KEY("noatime", KEY_KERN),
	FUSE_OPT_KEY("noexec", KEY_KERN),
	FUSE_OPT_KEY("nosuid", KEY_KERN),
	FUSE_OPT_KEY("nosymfollow", KEY_KERN),
	FUSE_OPT_KEY("nordonly", KEY_KERN),
	FUSE_OPT_KEY("nosync", KEY_KERN),
	FUSE_OPT_KEY("nounion", KEY_KERN),
	FUSE_OPT_KEY("nouserquota", KEY_KERN),
	FUSE_OPT_KEY("nogroupquota", KEY_KERN),
	FUSE_OPT_KEY("noclusterr", KEY_KERN),
	FUSE_OPT_KEY("noclusterw", KEY_KERN),
	FUSE_OPT_KEY("nosuiddir", KEY_KERN),
	FUSE_OPT_KEY("nosnapshot", KEY_KERN),
	FUSE_OPT_KEY("nomultilabel", KEY_KERN),
	FUSE_OPT_KEY("noacls", KEY_KERN),
	FUSE_OPT_KEY("noforce", KEY_KERN),
	FUSE_OPT_KEY("noupdate", KEY_KERN),
	FUSE_OPT_KEY("noro", KEY_KERN),
	FUSE_OPT_KEY("norw", KEY_KERN),
	FUSE_OPT_KEY("noauto", KEY_KERN),
	FUSE_OPT_KEY("noallow_other", KEY_KERN),
	FUSE_OPT_KEY("nodefault_permissions", KEY_KERN),
	FUSE_OPT_KEY("noprivate", KEY_KERN),
	FUSE_OPT_KEY("noneglect_shares", KEY_KERN),
	FUSE_OPT_KEY("nopush_symlinks_in", KEY_KERN),
	FUSE_OPT_KEY("allow_recursion", KEY_KERN),
	FUSE_OPT_KEY("auto_xattr", KEY_KERN),
	FUSE_OPT_KEY("automounted", KEY_IGNORED),
	FUSE_OPT_KEY("blocksize=", KEY_KERN),
	FUSE_OPT_KEY("daemon_timeout=", KEY_KERN),
	FUSE_OPT_KEY("defer_permissions", KEY_KERN),
	FUSE_OPT_KEY("direct_io", KEY_DIO),
	FUSE_OPT_KEY("excl_create", KEY_KERN),
	FUSE_OPT_KEY("extended_security", KEY_KERN),
	FUSE_OPT_KEY("fsid=", KEY_KERN),
	FUSE_OPT_KEY("fsname=", KEY_KERN),
	FUSE_OPT_KEY("fssubtype=", KEY_KERN),
	FUSE_OPT_KEY("fstypename=", KEY_KERN),
	FUSE_OPT_KEY("init_timeout=", KEY_KERN),
	FUSE_OPT_KEY("iosize=", KEY_KERN),
	FUSE_OPT_KEY("jail_symlinks", KEY_KERN),
	FUSE_OPT_KEY("kill_on_unmount", KEY_KERN),
	FUSE_OPT_KEY("local", KEY_KERN),
	FUSE_OPT_KEY("native_xattr", KEY_KERN),
	FUSE_OPT_KEY("negative_vncache", KEY_KERN),
	FUSE_OPT_KEY("noalerts", KEY_KERN),
	FUSE_OPT_KEY("noappledouble", KEY_KERN),
	FUSE_OPT_KEY("noapplexattr", KEY_KERN),
	FUSE_OPT_KEY("noattrcache", KEY_NOATTRCACHE),
	FUSE_OPT_KEY("noautonotify", KEY_KERN),
	FUSE_OPT_KEY("nobrowse", KEY_NOBROWSE),
	FUSE_OPT_KEY("nolocalcaches", KEY_KERN),
	FUSE_OPT_KEY("noping_diskarb", KEY_IGNORED),
	FUSE_OPT_KEY("noreadahead", KEY_KERN),
	FUSE_OPT_KEY("nosynconclose", KEY_KERN),
	FUSE_OPT_KEY("nosyncwrites", KEY_KERN),
	FUSE_OPT_KEY("noubc", KEY_KERN),
	FUSE_OPT_KEY("novncache", KEY_KERN),
	FUSE_OPT_KEY("ping_diskarb", KEY_IGNORED),
	FUSE_OPT_KEY("quiet", KEY_QUIET),
	FUSE_OPT_KEY("slow_statfs", KEY_KERN),
	FUSE_OPT_KEY("sparse", KEY_KERN),
	FUSE_OPT_KEY("subtype=", KEY_IGNORED),
	{ "volicon=%s", offsetof(struct mount_opts, volicon), 0 },
	FUSE_OPT_KEY("debug", KEY_DEBUG),
	FUSE_OPT_KEY("-d", KEY_DEBUG),
	{ "listen_addr=%s", offsetof(struct mount_opts, listen_addr), 0 },
	FUSE_OPT_KEY("nonamedattr", KEY_NONAMEDATTR),
	FUSE_OPT_KEY("namedattr", KEY_NAMEDATTR),
	FUSE_OPT_KEY("nfc", KEY_NFC),
	{ "rwsize=%d", offsetof(struct mount_opts, rwsize), 0 },
	FUSE_OPT_KEY("noatime", KEY_NOATIME),
	FUSE_OPT_KEY("nomtime", KEY_NOMTIME),
	{ "attrcache-timeout=%d", offsetof(struct mount_opts, attrcache_tm), 0 },
	{ "backend=%s", offsetof(struct mount_opts, backend), 0 },
	FUSE_OPT_END
};

unsigned get_max_read(struct mount_opts *mo)
{
	(void) mo;
	return 0;
}

struct fuse_mount_core_wait_arg {
	int fd;
};

static int file_exists(const char *filename)
{
	struct stat st;
	return stat(filename, &st) == 0;
}

static int fuse_mount_opt_proc(void *data, const char *arg, int key,
			       struct fuse_args *outargs)
{
	struct mount_opts *mo = data;

	switch (key) {
	case KEY_AUTO_CACHE:
		if (fuse_opt_add_opt(&mo->kernel_opts, "auto_cache") == -1 ||
		    fuse_opt_add_arg(outargs, "-oauto_cache") == -1)
			return -1;
		return 0;

	case KEY_ALLOW_ROOT:
		if (fuse_opt_add_opt(&mo->kernel_opts, "allow_other") == -1 ||
		    fuse_opt_add_arg(outargs, "-oallow_root") == -1)
			return -1;
		return 0;

	case KEY_RO:
		arg = "ro";
		mo->read_only = 1;
		/* fall through */
	case KEY_KERN:
		return fuse_opt_add_opt(&mo->kernel_opts, arg);

	case KEY_DIO:
		if (fuse_opt_add_opt(&mo->kernel_opts, "direct_io") == -1 ||
		    fuse_opt_add_arg(outargs, "-odirect_io") == -1)
			return -1;
		return 0;

	case KEY_IGNORED:
		return 0;
	case KEY_QUIET:
		quiet_mode = 1;
		return 0;
	case KEY_DEBUG:
		debug_mode = 1;
		return 1;
	case KEY_HELP:
	case KEY_VERSION:
		mo->ishelp = 1;
		return 1;
	case KEY_NONAMEDATTR:
		mo->nonamedattr = 1;
		return 0;
	case KEY_NAMEDATTR:
		mo->namedattr = 1;
		return 0;
	case KEY_NOATTRCACHE:
		mo->noattrcache = 1;
		return 0;
	case KEY_NOBROWSE:
		mo->nobrowse = 1;
		return 0;
	case KEY_NFC:
		mo->nfc = 1;
		return 0;
	case KEY_NOATIME:
		mo->noatime = 1;
		return 0;
	case KEY_NOMTIME:
		mo->nomtime = 1;
		return 0;
	default:
		return 1;
	}
}

static void *fuse_mount_core_wait(void *arg)
{
	struct fuse_mount_core_wait_arg *wait_arg = arg;
	char mount_cmd[] = "mount";
	int32_t status = -1;
	ssize_t rv;

	rv = send(wait_arg->fd, mount_cmd, strlen(mount_cmd), 0);
	if (rv == (ssize_t) strlen(mount_cmd))
		(void) recv(wait_arg->fd, &status, sizeof(status), MSG_WAITALL);

	free(wait_arg);
	return NULL;
}

static int fuse_darwin_read_exact(int fd, void *buf, size_t len)
{
	size_t total = 0;

	while (total < len) {
		ssize_t res = recv(fd, (char *) buf + total, len - total, 0);
		if (res == -1) {
			if (errno == EINTR || errno == EAGAIN || errno == ENOENT)
				continue;
			return -errno;
		}
		if (res == 0)
			return 0;
		total += (size_t) res;
	}

	return (int) total;
}

static ssize_t fuse_darwin_stream_read(int fd, void *buf, size_t buf_len,
				       void *userdata)
{
	struct fuse_in_header *hdr = buf;
	struct darwin_stream_locks *locks;
	size_t body_len;
	int res;

	(void) userdata;
	if (buf_len < sizeof(*hdr))
		return -EINVAL;

	locks = darwin_locks_for_fd(fd);
	if (locks == NULL)
		return -ENOMEM;

	pthread_mutex_lock(&locks->read_lock);
	pthread_cleanup_push(fuse_darwin_unlock_mutex, &locks->read_lock);

	res = fuse_darwin_read_exact(fd, buf, sizeof(*hdr));
	if (res < 0) {
		fuse_log(FUSE_LOG_ERR,
				 "fuse: failed reading request header: %s\n",
				 strerror(-res));
		goto out;
	}
	if (res == 0)
		goto out;

	if (hdr->len < sizeof(*hdr) || hdr->len > buf_len) {
		fuse_log(FUSE_LOG_ERR,
			 "fuse: invalid request length %u for opcode %u unique %llu (buffer %zu)\n",
			 hdr->len, hdr->opcode, (unsigned long long) hdr->unique, buf_len);
		res = -EIO;
		goto out;
	}
	body_len = hdr->len - sizeof(*hdr);
	if (body_len == 0) {
		res = (int) hdr->len;
		goto out;
	}

	res = fuse_darwin_read_exact(fd, (char *) buf + sizeof(*hdr),
				     body_len);
	if (res <= 0) {
		fuse_log(FUSE_LOG_ERR,
				 "fuse: failed reading request body for opcode %u unique %llu: %s\n",
				 hdr->opcode, (unsigned long long) hdr->unique,
				 strerror(-res));
		goto out;
	}

	res = (int) hdr->len;

out:
	pthread_cleanup_pop(1);
	return res;
}

static ssize_t fuse_darwin_stream_writev(int fd, struct iovec *iov, int count,
					 void *userdata)
{
	struct darwin_stream_locks *locks;
	ssize_t res;

	(void) userdata;
	locks = darwin_locks_for_fd(fd);
	if (locks == NULL)
		return -ENOMEM;
	pthread_mutex_lock(&locks->write_lock);
	pthread_cleanup_push(fuse_darwin_unlock_mutex, &locks->write_lock);
	res = writev(fd, iov, count);
	pthread_cleanup_pop(1);
	return res;
}

static const struct fuse_custom_io fuse_darwin_io = {
	.writev = fuse_darwin_stream_writev,
	.read = fuse_darwin_stream_read,
	.splice_receive = NULL,
	.splice_send = NULL,
	.clone_fd = NULL,
};

void fuse_darwin_session_terminate(struct fuse_session *se)
{
	if (se != NULL && se->fd >= 0) {
		struct darwin_mount_state *ms = darwin_mount_find_fd(se->fd);
		char unmount_cmd[] = "unmount";

		/*
		 * Deliver the helper's own unmount command before
		 * shutting the socket down. Otherwise a runtime close never
		 * reaches the helper, which falls back to SIGTERM/SIGKILL and
		 * leaves the kernel NFS mount entry behind.
		 */
		(void) send(se->fd, unmount_cmd, strlen(unmount_cmd), 0);
		(void) shutdown(se->fd, SHUT_RDWR);

		if (ms != NULL && ms->monitor_fd >= 0) {
			close(ms->monitor_fd);
			ms->monitor_fd = -1;
		}
	}
}

static void fuse_wait_for_child_exit(pid_t pid)
{
	const int grace_checks = 50;
	const int term_checks = 20;
	int status = 0;
	int checks;

	if (pid <= 0)
		return;

	for (checks = 0; checks < grace_checks; checks++) {
		pid_t rv = waitpid(pid, &status, WNOHANG);
		if (rv == pid)
			return;
		if (rv == -1) {
			if (errno == EINTR)
				continue;
			return;
		}
		usleep(100000);
	}

	fuse_log(FUSE_LOG_WARNING,
		 "fuse: helper pid %d did not exit after unmount, sending SIGTERM\n",
		 (int) pid);
	(void) kill(pid, SIGTERM);
	for (checks = 0; checks < term_checks; checks++) {
		pid_t rv = waitpid(pid, &status, WNOHANG);
		if (rv == pid)
			return;
		if (rv == -1) {
			if (errno == EINTR)
				continue;
			return;
		}
		usleep(100000);
	}

	fuse_log(FUSE_LOG_WARNING,
		 "fuse: helper pid %d still alive, sending SIGKILL\n",
		 (int) pid);
	(void) kill(pid, SIGKILL);
	while (waitpid(pid, &status, 0) == -1) {
		if (errno != EINTR)
			break;
	}
}

static int fuse_mount_core(const char *mountpoint, struct mount_opts *mopts,
			   struct darwin_mount_state *ms)
{
	int fd = -1;
	int fds[2];
	int mon_fds[2];
	char *mount_prog_path = NULL;
	const char *srv_path = NULL;
	int sndsize = 4 * 1024 * 1024;

	if (mountpoint == NULL) {
		fuse_log(FUSE_LOG_ERR, "missing or invalid mount point\n");
		return -1;
	}

	signal(SIGCHLD, SIG_DFL);

	srv_path = getenv("FUSE_NFSSRV_PATH");
	if (srv_path == NULL) {
		char *home_dir = getenv("HOME");
		if (home_dir != NULL) {
			static char srv_path_home[PATH_MAX];

			snprintf(srv_path_home, sizeof(srv_path_home), "%s/.fuse-t/%s",
				 home_dir, FUSE_NFSSRV_PROG);
			if (file_exists(srv_path_home))
				srv_path = srv_path_home;
		}
		if (srv_path == NULL)
			srv_path = FUSE_NFSSRV_PROG;
	}

	mount_prog_path = fuse_resource_path(srv_path);
	if (mount_prog_path == NULL) {
		fuse_log(FUSE_LOG_ERR, "fuse: mount program missing\n");
		return -1;
	}

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == -1)
		goto out;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, mon_fds) == -1)
		goto out_close_comm;

	setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &sndsize, sizeof(sndsize));
	setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &sndsize, sizeof(sndsize));
	setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &sndsize, sizeof(sndsize));
	setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &sndsize, sizeof(sndsize));

	ms->cpid = fork();
	if (ms->cpid == -1)
		goto out_close_all;

	if (ms->cpid == 0) {
		char daemon_path[PROC_PIDPATHINFO_MAXSIZE];
		char commfd[16];
		char rwsize_str[64];
		char attrtm_str[64];
		const char *argv[32];
		int a = 0;

		close(fds[1]);
		close(mon_fds[1]);

		if (proc_pidpath(getpid(), daemon_path, sizeof(daemon_path)) > 0)
			setenv("_FUSE_DAEMON_PATH", daemon_path, 1);

		snprintf(commfd, sizeof(commfd), "%d", fds[0]);
		setenv("_FUSE_COMMFD", commfd, 1);
		snprintf(commfd, sizeof(commfd), "%d", mon_fds[0]);
		setenv("_FUSE_MONFD", commfd, 1);
		setenv("_FUSE_COMMVERS", "2", 1);

		argv[a++] = mount_prog_path;
		if (mopts->listen_addr) {
			argv[a++] = "-l";
			argv[a++] = mopts->listen_addr;
		}
		if (debug_mode)
			argv[a++] = "-d";
		if (mopts->volname) {
			argv[a++] = "--volname";
			argv[a++] = mopts->volname;
		}
		if (mopts->read_only)
			argv[a++] = "-r";
		if (mopts->nonamedattr)
			argv[a++] = "--namedattr=false";
		if (mopts->namedattr)
			argv[a++] = "--namedattr=true";
		if (mopts->noattrcache)
			argv[a++] = "--attrcache=false";
		if (mopts->rwsize) {
			snprintf(rwsize_str, sizeof(rwsize_str), "--rwsize=%d",
				 mopts->rwsize);
			argv[a++] = rwsize_str;
		}
		if (mopts->nobrowse)
			argv[a++] = "--dontbrowse=true";
		if (mopts->nfc)
			argv[a++] = "--nfc=true";
		if (mopts->noatime)
			argv[a++] = "--noatime=true";
		if (mopts->nomtime)
			argv[a++] = "--nomtime=true";
		if (mopts->location) {
			argv[a++] = "--location";
			argv[a++] = mopts->location;
		}
		if (mopts->backend) {
			argv[a++] = "--backend";
			argv[a++] = mopts->backend;
		}
		if (mopts->attrcache_tm) {
			snprintf(attrtm_str, sizeof(attrtm_str),
				 "--attrcache-timeout=%d", mopts->attrcache_tm);
			argv[a++] = attrtm_str;
		}

		argv[a++] = mountpoint;
		argv[a] = NULL;

		setsid();
		freopen("/dev/null", "r", stdin);
		freopen("/dev/null", "w", stdout);
		freopen("/dev/null", "w", stderr);
		execv(mount_prog_path, (char **) argv);
		_exit(1);
	}

	close(fds[0]);
	close(mon_fds[0]);
	fd = fds[1];
	ms->monitor_fd = mon_fds[1];

	if (getenv("FUSE_NO_MOUNT") == NULL) {
		struct fuse_mount_core_wait_arg *arg;

		arg = calloc(1, sizeof(*arg));
		if (arg == NULL)
			goto out_fail_fd;

		arg->fd = mon_fds[1];
		if (pthread_create(&ms->wait_thread, NULL, &fuse_mount_core_wait,
				   arg) != 0) {
			free(arg);
			goto out_fail_fd;
		}
		ms->have_wait_thread = 1;
	}

	free(mount_prog_path);
	return fd;

out_fail_fd:
	close(fd);
	close(mon_fds[1]);
	ms->monitor_fd = -1;
	fd = -1;
	goto out_free;
out_close_all:
	close(mon_fds[0]);
	close(mon_fds[1]);
out_close_comm:
	close(fds[0]);
	close(fds[1]);
out:
	fd = -1;
out_free:
	free(mount_prog_path);
	return fd;
}

struct mount_opts *parse_mount_opts(struct fuse_args *args)
{
	struct mount_opts *mo;

	mo = calloc(1, sizeof(*mo));
	if (mo == NULL)
		return NULL;

	if (args &&
	    fuse_opt_parse(args, mo, fuse_mount_opts, fuse_mount_opt_proc) == -1) {
		destroy_mount_opts(mo);
		return NULL;
	}

	return mo;
}

void destroy_mount_opts(struct mount_opts *mo)
{
	if (mo == NULL)
		return;

	free(mo->kernel_opts);
	free(mo->modules);
	free(mo->volicon);
	free(mo->volname);
	free(mo->listen_addr);
	free(mo->location);
	free(mo->backend);
	free(mo);
}

void fuse_mount_version(void)
{
	if (!quiet_mode)
		fuse_log(FUSE_LOG_INFO, "Darwin mount helper is managed by fuse-t\n");
}

void fuse_kern_unmount(const char *mountpoint, int fd)
{
	char unmount_cmd[] = "unmount";
	struct darwin_mount_state *ms = darwin_mount_find_fd(fd);

	(void) mountpoint;
	if (fd > 0) {
		(void) send(fd, unmount_cmd, strlen(unmount_cmd), 0);
		darwin_locks_drop_fd(fd);
		close(fd);
	}

	if (ms != NULL) {
		if (ms->monitor_fd >= 0)
			close(ms->monitor_fd);

		if (ms->cpid != -1)
			fuse_wait_for_child_exit(ms->cpid);

		if (ms->have_wait_thread)
			pthread_join(ms->wait_thread, NULL);

		darwin_mount_drop_fd(fd);
	}
}

int fuse_kern_mount(struct fuse_session *se, const char *mountpoint,
		    struct mount_opts *mo)
{
	struct darwin_mount_state *ms;
	int fd;
	int res;

	if (mo == NULL)
		return -1;

	setenv("_FUSE_CALL_BY_LIB", "1", 1);

	if (mo->allow_other && mo->allow_root) {
		fuse_log(FUSE_LOG_ERR,
			 "fuse: allow_other and allow_root are mutually exclusive\n");
		return -1;
	}

	if (mo->ishelp)
		return 0;

	ms = darwin_mount_new();
	if (ms == NULL)
		return -1;

	fd = fuse_mount_core(mountpoint, mo, ms);
	if (fd < 0) {
		free(ms);
		return -1;
	}
	darwin_mount_register(ms, fd);

	if (se == NULL)
		return fd;

		res = fuse_session_custom_io(se, &fuse_darwin_io,
					    sizeof(struct fuse_custom_io), fd);
	if (res != 0) {
		darwin_locks_drop_fd(fd);
		darwin_mount_drop_fd(fd);
		close(fd);
		return -1;
	}

	return fd;
}

#endif /* __APPLE__ */
