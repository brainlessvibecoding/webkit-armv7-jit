/* Linked into each library of a build that makes a profile (webkit-xbuild.py --pgo generate). WebKit's processes leave
 * with _exit() or are killed, so the profile runtime's own writer at exit mostly never runs, and where it does it must
 * not meet this one. With C01_PROFILE_DIR set, a thread waits for the file "dump" in that directory and then adds the
 * library's counters, once, to the one file that all processes share for the library; "done-PID-..." tells the end. */
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int __llvm_profile_write_file(void);
void __llvm_profile_set_filename(const char *);

static char trigger[256], done[256], merged[256];

static void *writer(void *arg)
{
	int fd;

	(void)arg;
	while (access(trigger, F_OK))
		sleep(1);
	__llvm_profile_set_filename(merged);
	if (__llvm_profile_write_file())
		snprintf(done + strlen(done), sizeof(done) - strlen(done), "-failed");
	__llvm_profile_set_filename("/dev/null");
	fd = open(done, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	if (fd >= 0)
		close(fd);
	return NULL;
}

__attribute__((constructor)) static void start(void)
{
	const char *dir = getenv("C01_PROFILE_DIR");
	pthread_t thread;

	__llvm_profile_set_filename("/dev/null");
	if (!dir)
		return;
	snprintf(trigger, sizeof(trigger), "%s/dump", dir);
	/* %m: the library's own signature, and the counters of the processes added up under a lock */
	snprintf(merged, sizeof(merged), "%s/%%m.profraw", dir);
	snprintf(done, sizeof(done), "%s/done-%d-%lx", dir, getpid(), (unsigned long)done);
	if (!pthread_create(&thread, NULL, writer, NULL))
		pthread_detach(thread);
}
