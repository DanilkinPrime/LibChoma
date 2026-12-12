// gamelog.cpp - tiny Android library that copies the game's OWN log (what logcat would show)
// into a text file, so you can see why a game hangs or crashes without a PC / adb.
// No hooks, no Dobby, no il2cpp offsets.
//
// Result file (open it with any file manager):
//   /sdcard/Android/data/<package>/files/gamelog.txt
// It is rewritten on every game start and every line is written straight to disk.
//
// Build (Android NDK, arm64-v8a):
//   $NDK/toolchains/llvm/prebuilt/<host>/bin/aarch64-linux-android24-clang++ -shared -fPIC -O2 -o libgamelog.so gamelog.cpp
//
// Load it: make libmain.so depend on it (no smali needed), on the PC:
//   patchelf --add-needed libgamelog.so lib/arm64-v8a/libmain.so
// and put libgamelog.so next to libmain.so in the APK (lib/arm64-v8a/).

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef GAMELOG_CMD
#define GAMELOG_CMD "logcat -v threadtime 2>&1"   // an app only sees its own log lines
#endif

static int g_fd = -1;

static void Put(const char *fmt, ...) {
    if (g_fd < 0) return;
    char msg[600], line[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    time_t t = time(nullptr);
    struct tm tm_;
    localtime_r(&t, &tm_);
    int n = snprintf(line, sizeof line, "[gamelog %02d:%02d:%02d] %s\n", tm_.tm_hour, tm_.tm_min, tm_.tm_sec, msg);
    if (n > 0) (void)!write(g_fd, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1));
}

static void OpenLog() {
    if (g_fd >= 0) return;
#ifdef GAMELOG_TEST_FILE
    g_fd = open(GAMELOG_TEST_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    return;
#endif
    char pkg[256] = {0};
    if (FILE *f = fopen("/proc/self/cmdline", "r")) {
        (void)!fread(pkg, 1, sizeof pkg - 1, f);
        fclose(f);
    }
    if (!pkg[0]) return;
    const char *roots[] = {"/storage/emulated/0/Android/data", "/sdcard/Android/data"};
    for (const char *root : roots) {
        char d1[400], d2[420], path[460];
        snprintf(d1, sizeof d1, "%s/%s", root, pkg);
        snprintf(d2, sizeof d2, "%s/files", d1);
        snprintf(path, sizeof path, "%s/gamelog.txt", d2);
        mkdir(d1, 0771);
        mkdir(d2, 0771);
        g_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (g_fd >= 0) return;
    }
}

// crash note: signal, fault address and where it happened (module + offset), then the
// previous handler runs so Android still produces its normal crash report.
static struct sigaction g_old[32];
static void CrashHandler(int sig, siginfo_t *si, void *ctx) {
    uintptr_t pc = 0;
#if defined(__aarch64__)
    if (ctx) pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext.pc;
#endif
    Put("!!! CRASH signal %d code %d fault_addr %p pc %p", sig, si ? si->si_code : -1, si ? si->si_addr : nullptr, (void *)pc);
    Dl_info di;
    if (pc && dladdr((void *)pc, &di) && di.dli_fname)
        Put("!!! pc in %s +0x%lX", di.dli_fname, (unsigned long)(pc - (uintptr_t)di.dli_fbase));
    struct sigaction *o = &g_old[sig];
    sigaction(sig, o, nullptr);
    if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) o->sa_sigaction(sig, si, ctx);
    else if (!(o->sa_flags & SA_SIGINFO) && o->sa_handler && o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) o->sa_handler(sig);
    else raise(sig);
}

static void *Worker(void *) {
    OpenLog();
    if (g_fd < 0) return nullptr;
    Put("gamelog started, pid %d uid %d", (int)getpid(), (int)getuid());
    FILE *p = popen(GAMELOG_CMD, "r");
    if (!p) {
        Put("cannot start logcat (popen failed)");
        return nullptr;
    }
    char line[2048];
    size_t total = 0;
    while (fgets(line, sizeof line, p)) {
        size_t n = strlen(line);
        (void)!write(g_fd, line, n);
        total += n;
        if (total > (40u << 20)) {
            Put("log file reached 40 MB, stopping");
            break;
        }
    }
    Put("log stream ended");
    pclose(p);
    return nullptr;
}

__attribute__((constructor)) static void GameLogInit() {
    // the logcat helper process inherits our environment: never start again inside it
    if (getenv("GAMELOG_CHILD")) return;
    setenv("GAMELOG_CHILD", "1", 1);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = CrashHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    int sigs[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL};
    OpenLog();   // open early so crash notes work even before the logcat thread runs
    for (int s : sigs) sigaction(s, &sa, &g_old[s]);
    pthread_t th;
    if (pthread_create(&th, nullptr, Worker, nullptr) == 0) pthread_detach(th);
}
