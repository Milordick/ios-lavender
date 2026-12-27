/*
 * What may this program do? The exit code: 1 write a file, 2 a socket, 4 a new process, 8 a driver, 16 read a file,
 * 32 it is told that it is sandboxed. Signed for the profile blastdoor-messages: 48; otherwise 31 (kernel 0344).
 */
#include <stddef.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <mach/mach.h>

extern int sandbox_check(int pid, const char *op, int type, ...);
typedef unsigned int io_object;
extern io_object IOServiceGetMatchingService(unsigned int port, void *match);
extern void *IOServiceMatching(const char *name);
extern int IOServiceOpen(io_object s, unsigned int task, unsigned int type, unsigned int *c);

int main(void)
{
    char b[16];
    unsigned int c = 0;
    int r = 0;
    if (setgid(501) || setuid(501)) {      /* XNU asks no policy about files for a process with the kernel's own credentials */
        return 99;
    }
    int f = open("/private/var/tmp/sweet-sandboxtest.tmp", O_CREAT | O_WRONLY, 0600);
    r |= f >= 0 ? 1 : 0;
    if (f >= 0) {
        close(f);
        unlink("/private/var/tmp/sweet-sandboxtest.tmp");
    }
    f = socket(AF_INET, SOCK_STREAM, 0);
    r |= f >= 0 ? 2 : 0;
    if (f >= 0) {
        close(f);
    }
    pid_t p = fork();
    if (p == 0) {
        _exit(0);
    }
    r |= p > 0 ? 4 : 0;
    if (p > 0) {
        waitpid(p, NULL, 0);
    }
    io_object s = IOServiceGetMatchingService(0, IOServiceMatching("IOCoreSurfaceRoot"));
    int e = s ? IOServiceOpen(s, mach_task_self(), 0, &c) : -1;
    r |= e == 0 ? 8 : 0;
    f = open("/System/Library/CoreServices/SystemVersion.plist", O_RDONLY);
    r |= f >= 0 && read(f, b, sizeof(b)) > 0 ? 16 : 0;
    return r | (sandbox_check(getpid(), NULL, 0) ? 32 : 0);
}
