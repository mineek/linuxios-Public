// Control flow across the native/interpreted boundary. Built for the guest and
// run from a file that is not in a pack, so main is interpreted and the
// libraries are native.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <regex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <execinfo.h>
#include <setjmp.h>
#include <signal.h>
#include <dlfcn.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <sys/wait.h>
#include <unistd.h>

static jmp_buf jb;
static int hits, bad;
static void check(const char *name, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", name); bad += !ok; }
extern "C" {
int cmp(const void *a, const void *b) { return *(int *) a - *(int *) b; }
int cmp_jump(const void *, const void *) { longjmp(jb, 1); }
int cmp_throw(const void *, const void *) { throw std::runtime_error("callback"); }
int cmp_fork(const void *a, const void *b) {
    if (!hits) {
        hits = 1;
        pid_t p = fork();
        if (p) { int st; waitpid(p, &st, 0); hits = WEXITSTATUS(st); }
    }
    return cmp(a, b);
}
void on_signal(int) { hits++; }
int cmp_trace(const void *a, const void *b) { void *f[64]; if (backtrace(f, 64) < 4) hits++; return cmp(a, b); }
static volatile long ticks;
void on_tick(int) { ticks = ticks + 1; }
static ucontext_t uc_main, uc_co;
void co() { for (int i = 0; i < 1000; i++) { hits++; swapcontext(&uc_co, &uc_main); } }
static __thread int tls = 5;
static void (*const native_handler)(int) = (void (*)(int)) (int (*)(int)) abs;
}
int main() {
    setvbuf(stdout, 0, _IONBF, 0);
    std::vector<int> v, w;
    for (int i = 0; i < 1000; i++) v.push_back(i * 7919 % 1000);
    w = v; qsort(w.data(), w.size(), 4, cmp);
    check("callback", std::is_sorted(w.begin(), w.end()));
    for (int i = 0; i < 100; i++) if (!setjmp(jb)) { w = v; qsort(w.data(), w.size(), 4, cmp_jump); } else hits++;
    check("longjmp", hits == 100);
    int c = 0;
    for (int i = 0; i < 200; i++) try { w = v; qsort(w.data(), w.size(), 4, cmp_throw); } catch (std::exception &) { c++; }
    check("throw through native frames", c == 200);
    c = 0;
    try { std::stoi("zz"); } catch (std::invalid_argument &) { c++; }
    try { v.at(100000); } catch (std::out_of_range &) { c++; }
    check("throw from native", c == 2);
    hits = 0;
    pid_t me = getpid();
    w = v; qsort(w.data(), w.size(), 4, cmp_fork);
    if (getpid() != me) {
        try { std::stoi("q"); } catch (...) { _exit(std::is_sorted(w.begin(), w.end()) ? 42 : 1); }
        _exit(2);
    }
    check("fork inside callback", hits == 42);
    std::vector<std::thread> t;
    std::atomic<int> n{0};
    for (int i = 0; i < 8; i++) t.emplace_back([&] { for (int k = 0; k < 300; k++) try { std::stoi("x"); } catch (...) { n++; } });
    for (auto &x : t) x.join();
    check("throw in threads", n == 2400);
    hits = 0; signal(SIGUSR1, on_signal);
    for (int i = 0; i < 1000; i++) raise(SIGUSR1);
    check("signals", hits == 1000);
    void *b[32];
    check("backtrace", backtrace(b, 32) >= 2);
    std::smatch m; std::string s = "xxaaab";
    check("regex", std::regex_search(s, m, std::regex("(a+)b")) && m[1] == "aaa");
    hits = 0; w = v; qsort(w.data(), w.size(), 4, cmp_trace);
    check("unwinding, then returning through the same frames", !hits && std::is_sorted(w.begin(), w.end()));
    signal(SIGUSR2, native_handler);
    for (int i = 0; i < 1000; i++) raise(SIGUSR2);
    check("native signal handler", true);
    // Interrupted at arbitrary instructions, with a handler of either kind.
    for (int kind = 0; kind < 2; kind++) {
        signal(SIGALRM, kind ? native_handler : on_tick);
        itimerval it = {{0, 200}, {0, 200}}, off = {};
        bool good = true;
        setitimer(ITIMER_REAL, &it, 0);
        for (int i = 0; i < 400; i++) {
            std::string x(100000, 'a' + i % 26), y = x;
            good &= x == y && memchr(x.data(), '!', x.size()) == nullptr;
            w = v; std::sort(w.begin(), w.end()); w = v; qsort(w.data(), w.size(), 4, cmp); good &= std::is_sorted(w.begin(), w.end());
            char num[64]; double d = i * 1.37; snprintf(num, sizeof num, "%.17g", d); good &= strtod(num, 0) == d;
        }
        setitimer(ITIMER_REAL, &off, 0);
        check(kind ? "timer, native handler" : "timer, interpreted handler", good && (kind || ticks > 5));
    }
    static char stack[65536];
    getcontext(&uc_co); uc_co.uc_stack.ss_sp = stack; uc_co.uc_stack.ss_size = sizeof stack; uc_co.uc_link = &uc_main;
    makecontext(&uc_co, co, 0); hits = 0;
    for (int i = 0; i < 1000; i++) swapcontext(&uc_main, &uc_co);
    check("coroutines", hits == 1000);
    auto f = (double (*)(double)) dlsym(RTLD_DEFAULT, "strtod");
    void *h = dlopen("libz.so.1", RTLD_LAZY); auto z = h ? (const char *(*)()) dlsym(h, "zlibVersion") : nullptr;
    check("dlopen and dlsym", f && z && z()[0] == '1' && !dlsym(h, "no_such_symbol") && dlerror());
    std::thread([] { tls++; check("thread local", tls == 6); }).join();
    check("thread local", tls == 5);
    return bad != 0;
}
