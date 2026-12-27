/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    LoginSessionTests.cpp

Abstract:

    Regression tests for the login-session timeout decision logic of
    CreateLoginSession() (src/linux/init/config.cpp).

    The behavior cases compile the PRODUCTION CreateLoginSession() body: the
    build extracts the definition text verbatim from src/linux/init/config.cpp
    (test/linux/init/extract_production.py) into
    production_CreateLoginSession.inc, which is #include'd below against
    dependency shims (virtual clock, modeled forkpty, systemctl stub). A
    change to the production decision logic is therefore compiled into this
    test instead of being mirrored by hand.

    forkpty() is modeled per POSIX: *amaster receives the pty master fd and the
    return value is the child pid (fd != pid, so a waitpid() call that passes
    the fd instead of the pid is observable). The SIGCHLD auto-reap
    disposition is modeled: a child that exits while SIGCHLD is SIG_IGN has
    its status discarded (waitpid -> ECHILD), like the interop-server startup
    disposition in config.cpp. The modeled signal() also returns the previous
    disposition, so the production's save/restore of it is observable.

    Each case runs in a forked process so the function-local static
    LoginSessions memoization map starts empty and cannot leak between cases.

    Hand-written models are compiled alongside as controls: the legacy
    fixed-budget baseline, and the two historical bug shapes (waitpid on the
    pty master fd; SIG_DFL after forkpty), proving the harness detects them.

    Structural assertions additionally parse src/linux/init/config.cpp (path
    passed as argv[1]) so the fd/pid mix-up and the SIGCHLD ordering cannot
    silently return.

    Build & run (Linux):

        python3 test/linux/init/extract_production.py \
            src/linux/init/config.cpp \
            test/linux/init/production_CreateLoginSession.inc
        g++ -std=c++20 -O2 -Wall -Wextra \
            test/linux/init/LoginSessionTests.cpp -o login_session_tests
        ./login_session_tests src/linux/init/config.cpp

--*/

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

static double g_now_s = 0.0; // virtual seconds since boot
static std::vector<std::string> g_log;

#define LOG_ERROR(...) g_log.push_back(std::format("ERROR " __VA_ARGS__))
#define LOG_CAUGHT_EXCEPTION() g_log.push_back("ERROR caught exception")
#define THROW_ERRNO(e) throw std::runtime_error(std::format("errno {}", (e)))

namespace wil {
struct scope_exit_t
{
    std::function<void()> f;
    explicit scope_exit_t(std::function<void()> fn) : f(std::move(fn)) {}
    void reset() { f = nullptr; }
    ~scope_exit_t() { if (f) f(); }
};
inline scope_exit_t scope_exit(std::function<void()> fn) { return scope_exit_t(std::move(fn)); }
} // namespace wil

namespace wsl::shared::retry {
constexpr auto AlwaysRetry = []() { return true; };
// Virtual-clock mirror of src/shared/inc/retryshared.h (same loop/deadline semantics,
// sleep replaced by a virtual advance equal to the period).
template <typename T, typename TPeriod, typename TTimeout>
T RetryWithTimeout(
    const std::function<T()>& routine,
    TPeriod retryPeriod,
    TTimeout timeout,
    const std::function<bool()>& retryPred = AlwaysRetry)
{
    double stop = g_now_s + std::chrono::duration_cast<std::chrono::duration<double>>(timeout).count();
    double period = std::chrono::duration_cast<std::chrono::duration<double>>(retryPeriod).count();
    for (;;)
    {
        try
        {
            return routine();
        }
        catch (...)
        {
            if (!retryPred() || g_now_s > stop)
            {
                throw;
            }
            g_now_s += period;
        }
    }
}
} // namespace wsl::shared::retry

namespace wsl::linux {
struct CgroupNamespaceFd
{
    int get() const { return -1; }
    explicit operator bool() const { return false; }
};
struct WslDistributionConfig
{
    int BootInitTimeout = 10 * 1000; // WslDistributionConfig.h:74 default
    CgroupNamespaceFd CgroupNamespace;
};
} // namespace wsl::linux

// ---------------- boot model ----------------
struct BootModel
{
    double t_request_s = 0.0;     // when /init sent CreateLoginSession
    double t_active_s = -1.0;     // user@UID 'Started' (measured); <0 => never active
    double t_child_exit_s = -1.0; // login child exits; <0 => stays alive (success shape)
    int child_status = 0;         // exit code (if child_signal == 0)
    int child_signal = 0;         // !=0 => child is killed by this signal
    bool unit_failed = false;     // systemctl is-active returns "failed\n"
};
static BootModel g_model;
static constexpr double ExecCost = 0.25;

// Models a concurrent process-wide reaper (waitpid(-1)) stealing the login child's exit
// status before CreateLoginSession's waitpid(LoginPid) runs, so the code under test sees
// ECHILD. init.cpp does run waitpid(-1) reapers: the InitEntryUtilityVm main loop reaps
// every child when it watches a distro init pid through a signalfd, command relay
// processes reap on their own, and the shutdown thread reaps during teardown. They are
// not in the interop worker thread that calls this function, but the fail-safe for losing
// the status is exercised explicitly here. See config.cpp structural assertion
// "no waitpid(-1)".
static bool g_reaper_eats_status = false;

// SIGCHLD disposition as the interop-server startup leaves it (SIG_IGN). The modeled
// signal() below updates this flag instead of touching the real disposition, so the
// auto-reap behavior below is deterministic. It also returns the previous disposition so
// the save/restore pattern is observable: a hard-coded SIG_IGN restore would clobber a
// SIG_DFL steady state (e.g. a signalfd SIGCHLD watcher running in the same process).
static bool g_sigchld_ignored = true;

static void (*HarnessSignal(int sig, void (*handler)(int)))(int)
{
    void (*previous)(int) = SIG_DFL;
    if (sig == SIGCHLD)
    {
        previous = g_sigchld_ignored ? SIG_IGN : SIG_DFL;
        g_sigchld_ignored = (handler == SIG_IGN);
    }
    return previous;
}
#define signal HarnessSignal

// child lifecycle via pipe: parent writes when virtual clock passes exit time; child exits.
static int g_pipe_write = -1;
static pid_t g_child_pid = 0;
static int g_master_fd = -1; // models the pty master fd (intentionally != the child pid)
static bool g_child_killed = false;
static bool g_child_reaped = false;

static void EnsureChild()
{
    if (g_child_pid > 0)
    {
        return;
    }
    int fds[2];
    if (pipe(fds) != 0)
    {
        perror("pipe");
        exit(1);
    }
    pid_t pid = fork();
    if (pid == 0)
    {
        close(fds[1]);
        char b = 0;
        ssize_t r = read(fds[0], &b, 1); // blocks until parent signals exit (or EOF on cleanup)
        _exit(r == 1 ? static_cast<unsigned char>(b) : 0);
    }
    close(fds[0]);
    g_pipe_write = fds[1];
    g_child_pid = pid;
    g_child_killed = false;
    g_child_reaped = false;
    if (g_master_fd < 0)
    {
        g_master_fd = open("/dev/null", O_RDONLY);
        if (g_master_fd < 0)
        {
            perror("open /dev/null");
            exit(1);
        }
    }
}

// Wait deterministically until the real child is a zombie, WITHOUT consuming its exit
// status: waitid(..., WNOWAIT) observes the state and a later waitpid() by the code under
// test still collects the status.
static void ObserveChildExit()
{
    siginfo_t Info;
    for (int i = 0; i < 5000; ++i)
    {
        std::memset(&Info, 0, sizeof(Info));
        if (waitid(P_PID, static_cast<id_t>(g_child_pid), &Info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
            Info.si_pid == g_child_pid)
        {
            return;
        }
        struct timespec ts{0, 1000 * 1000}; // 1 ms
        nanosleep(&ts, nullptr);
    }
    fprintf(stderr, "harness: child %d did not terminate\n", static_cast<int>(g_child_pid));
    exit(2);
}

static void SignalChildExit()
{
    if (g_child_killed || g_child_pid <= 0)
    {
        return;
    }
    g_child_killed = true;
    if (g_model.child_signal != 0)
    {
        kill(g_child_pid, g_model.child_signal);
    }
    else if (g_pipe_write >= 0)
    {
        char b = static_cast<char>(g_model.child_status);
        [[maybe_unused]] auto n = write(g_pipe_write, &b, 1);
        close(g_pipe_write);
        g_pipe_write = -1;
    }
    ObserveChildExit();
    if (g_sigchld_ignored || g_reaper_eats_status)
    {
        // Either the SIG_IGN disposition auto-reaps, or a concurrent waitpid(-1) reaper
        // steals the status. In both cases the code under test later sees ECHILD.
        int st = 0;
        waitpid(g_child_pid, &st, 0);
        g_child_reaped = true;
    }
}

// POSIX forkpty() semantics: parent receives the child pid as return value and the pty
// master fd through *amaster. If the modeled exit time has already passed at fork time,
// the child exits immediately (before returning from forkpty).
static int forkpty(int* amaster, const char* /*name*/, const void* /*termp*/, const void* /*winp*/)
{
    EnsureChild();
    if (g_model.t_child_exit_s >= 0 && g_model.t_child_exit_s <= g_now_s)
    {
        SignalChildExit();
    }
    *amaster = g_master_fd;
    return static_cast<int>(g_child_pid);
}

static void MaybeKillChild()
{
    if (g_child_killed || g_child_pid <= 0 || g_model.t_child_exit_s < 0)
    {
        return;
    }
    if (g_now_s >= g_model.t_child_exit_s)
    {
        SignalChildExit();
    }
}

static void CleanupChild()
{
    if (g_child_pid <= 0)
    {
        return;
    }
    if (g_pipe_write >= 0)
    {
        close(g_pipe_write);
        g_pipe_write = -1;
    }
    if (!g_child_reaped)
    {
        int st = 0;
        waitpid(g_child_pid, &st, 0);
    }
    g_child_pid = 0;
    g_child_killed = false;
    g_child_reaped = false;
}

// ---------------- injected dependencies of CreateLoginSession ----------------
static int UtilExecCommandLine(const char* cmd, std::string* output, const std::vector<int>& /*expected*/, bool /*print*/)
{
    g_now_s += ExecCost;
    MaybeKillChild();
    std::string s = cmd;
    if (s.find("is-active") != std::string::npos)
    {
        if (g_model.unit_failed)
        {
            *output = "failed\n";
            return 1;
        }
        if (g_model.t_active_s >= 0 && g_now_s >= g_model.t_active_s)
        {
            *output = "active\n";
            return 0;
        }
        *output = "inactive\n";
        return 3;
    }
    return 1;
}

#define CGROUP_MOUNTPOINT "/sys/fs/cgroup"
#define WSL_USER_NON_SYSTEMD_CGROUP_DIR "/wsl-user"
static int UtilMoveSelfToCgroup(const std::string&, const std::string&)
{
    return 0;
}
static int UtilEnterCgroupNamespace(int, const std::string&)
{
    return 0;
}

// The PRODUCTION implementation, extracted verbatim from src/linux/init/config.cpp by
// test/linux/init/extract_production.py at build time.
#include "production_CreateLoginSession.inc"

static bool CreateLoginSession_Production(uid_t Uid)
{
    wsl::linux::WslDistributionConfig Config; // default BootInitTimeout, no cgroup namespace
    return CreateLoginSession(Config, "user", Uid);
}

// ---------------- control models (hand-written, not production) ----------------
// Original fixed-budget shape (baseline).
static bool CreateLoginSession_Legacy(uid_t Uid)
{
    static std::mutex LoginSessionsLock;
    static std::map<uid_t, int> LoginSessions;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    int LoginLeader;
    const int Result = forkpty(&LoginLeader, nullptr, nullptr, nullptr);
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }

    LoginSessions.emplace(Uid, LoginLeader);

    if (wsl::linux::WslDistributionConfig{}.BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine(cmd.c_str(), &Output, {0}, false);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{wsl::linux::WslDistributionConfig{}.BootInitTimeout});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// Historical bug shape #1: waitpid() called with the pty master fd (LoginLeader)
// instead of the child pid -> ECHILD -> fail-fast dead. Kept so the harness proves
// it detects that regression.
static bool CreateLoginSession_WaitpidOnFd(uid_t Uid)
{
    static std::mutex LoginSessionsLock;
    static std::map<uid_t, int> LoginSessions;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    signal(SIGCHLD, SIG_DFL);
    auto restoreDisposition = wil::scope_exit([]() { signal(SIGCHLD, SIG_IGN); });

    int LoginLeader;
    const int Result = forkpty(&LoginLeader, nullptr, nullptr, nullptr);
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }

    LoginSessions.emplace(Uid, LoginLeader);

    if (wsl::linux::WslDistributionConfig{}.BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine(cmd.c_str(), &Output, {0}, false);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    int Status = 0;
                    if (waitpid(LoginLeader, &Status, WNOHANG) == LoginLeader) // BUG: fd, not pid
                    {
                        if ((WIFEXITED(Status) && WEXITSTATUS(Status) != 0) || WIFSIGNALED(Status))
                        {
                            return false;
                        }
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{wsl::linux::WslDistributionConfig{}.BootInitTimeout + LoginSessionGraceTimeout.count()});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// Historical bug shape #2: SIG_DFL after forkpty (child can be auto-reaped before the
// parent preserves its status).
static bool CreateLoginSession_SigDflAfterFork(uid_t Uid)
{
    static std::mutex LoginSessionsLock;
    static std::map<uid_t, int> LoginSessions;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    int LoginLeader;
    const int Result = forkpty(&LoginLeader, nullptr, nullptr, nullptr); // SIGCHLD still ignored at fork
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }

    LoginSessions.emplace(Uid, LoginLeader);
    const pid_t LoginPid = Result;

    signal(SIGCHLD, SIG_DFL); // BUG: too late; an early exit was already auto-reaped
    auto restoreDisposition = wil::scope_exit([]() { signal(SIGCHLD, SIG_IGN); });

    if (wsl::linux::WslDistributionConfig{}.BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine(cmd.c_str(), &Output, {0}, false);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    int Status = 0;
                    if (waitpid(LoginPid, &Status, WNOHANG) == LoginPid)
                    {
                        if ((WIFEXITED(Status) && WEXITSTATUS(Status) != 0) || WIFSIGNALED(Status))
                        {
                            LOG_ERROR("login for uid={} exited with status {}", Uid, WEXITSTATUS(Status));
                            return false;
                        }
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{wsl::linux::WslDistributionConfig{}.BootInitTimeout + LoginSessionGraceTimeout.count()});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// ---------------- case driver ----------------
struct Case
{
    const char* name;
    double req;
    double act;
    double child_exit;
    int child_status;
    int child_signal;
    bool unit_failed;
    bool reaper; // a concurrent waitpid(-1) reaper steals the child's exit status
    bool expect_warn_legacy;
    double expect_waited_current_min; // min seconds for the production shape (<0 => don't check)
    double expect_waited_current_max; // max seconds for the production shape (<0 => don't check)
    bool expect_warn_current;
    const char* expect_log_current; // substring expected in the production's last log line (nullptr => don't check)
};

struct RunOutcome
{
    int ret; // 1 = CreateLoginSession returned true, 0 = false, -1 = harness failure
    double waited;
    char lastlog[200];
};
static_assert(std::is_trivially_copyable_v<RunOutcome>);

static int g_fail = 0;

// Run one case in a forked process: the production function's function-local static
// LoginSessions memoization map starts empty in every case.
static RunOutcome RunIsolated(const std::function<bool()>& fn)
{
    int fds[2];
    if (pipe(fds) != 0)
    {
        perror("pipe");
        exit(1);
    }
    pid_t pid = fork();
    if (pid == 0)
    {
        close(fds[0]);
        g_now_s = g_model.t_request_s;
        g_sigchld_ignored = true; // interop-server startup disposition (modeled)
        g_child_pid = 0;
        g_pipe_write = -1;
        g_master_fd = -1;
        g_child_killed = false;
        g_child_reaped = false;
        g_log.clear();

        RunOutcome out{};
        bool ret = fn();
        out.ret = ret ? 1 : 0;
        out.waited = g_now_s - g_model.t_request_s;
        out.lastlog[0] = '\0';
        if (!g_log.empty())
        {
            std::snprintf(out.lastlog, sizeof(out.lastlog), "%s", g_log.back().c_str());
        }
        CleanupChild();
        [[maybe_unused]] auto n = write(fds[1], &out, sizeof(out));
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    RunOutcome out{};
    out.ret = -1;
    out.waited = -1.0;
    out.lastlog[0] = '\0';
    char buf[sizeof(RunOutcome)];
    size_t got = 0;
    while (got < sizeof(buf))
    {
        ssize_t r = read(fds[0], buf + got, sizeof(buf) - got);
        if (r <= 0)
        {
            break;
        }
        got += static_cast<size_t>(r);
    }
    close(fds[0]);
    if (got == sizeof(buf))
    {
        std::memcpy(&out, buf, sizeof(out));
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return out;
}

// Checks both bounds: timeout-path cases carry a lower bound so a warning produced by
// stopping to poll early (before the full BootInitTimeout + grace window) is rejected,
// and expect_log pins which path produced the warning (timeout vs affirmative failure).
static void RunCase(
    const Case& c,
    const char* label,
    const std::function<bool(uid_t)>& fn,
    bool expect_warn,
    double min_waited,
    double max_waited,
    const char* expect_log)
{
    g_model = BootModel{c.req, c.act, c.child_exit, c.child_status, c.child_signal, c.unit_failed};
    g_reaper_eats_status = c.reaper;
    RunOutcome out = RunIsolated([&]() { return fn(1000); });
    g_reaper_eats_status = false;
    bool warned = out.ret == 0;
    bool ok = (out.ret >= 0) && (warned == expect_warn) && (min_waited < 0 || out.waited >= min_waited) &&
              (max_waited < 0 || out.waited <= max_waited) &&
              (expect_log == nullptr || std::strstr(out.lastlog, expect_log) != nullptr);
    if (!ok)
    {
        g_fail++;
    }
    printf("%-22s %-10s result=%-5s warn=%-3s waited=%5.1fs expect_warn=%-3s %s   %s\n",
           c.name,
           label,
           out.ret == 1 ? "ok" : (out.ret == 0 ? "FAIL" : "HARNESS"),
           warned ? "Y" : "n",
           out.waited,
           expect_warn ? "Y" : "n",
           ok ? "PASS" : "FAIL",
           out.lastlog);
}

// Measured anchors (seconds since boot) from 20-round cold-start trials; child stays
// alive on these boots (the /bin/login session leader survives the session).
// Timeout-path cases (login_exit_0, stuck, late_beyond_grace) assert min 70 s = 10 s
// BootInitTimeout + 60 s LoginSessionGraceTimeout before the warning is accepted.
static Case g_bootCases[] = {
    {"iter01",        6.41,  6.50, -1, 0, 0, false, false, false, -1,   -1,   false, nullptr},
    {"iter12",        7.09, 12.82, -1, 0, 0, false, false, false, -1,   10.5, false, nullptr},
    {"iter14",        0.02, 31.46, -1, 0, 0, false, false, true,  -1,   32.0, false, nullptr},
    {"iter15",        0.02, 33.55, -1, 0, 0, false, false, true,  -1,   34.0, false, nullptr},
    {"iter17",        4.32, 16.10, -1, 0, 0, false, false, true,  -1,   16.5, false, nullptr},
    {"iter20",        5.82, 28.24, -1, 0, 0, false, false, true,  -1,   28.5, false, nullptr},
};

static Case g_edgeCases[] = {
    {"login_exit_1",        7.0, -1.0, 10.0, 1, 0,       false, false, true, -1,   12.0, true, "exited with status 1"},
    {"login_signaled",      7.0, -1.0, 10.0, 0, SIGKILL, false, false, true, -1,   12.0, true, "was signaled with 9"},
    {"login_exit_0",        7.0, -1.0, 10.0, 0, 0,       false, false, true, 70.0, 75.0, true, "Timed out waiting for user session"},
    {"login_exit_0_active", 7.0, 20.0, 10.0, 0, 0,       false, false, true, -1,   -1,   false, nullptr},
    {"unit_failed",         7.0, -1.0, -1.0, 0, 0,       true,  false, true, -1,   10.0, true, "returned: failed"},
    {"stuck",               7.0, -1.0, -1.0, 0, 0,       false, false, true, 70.0, 75.0, true, "Timed out waiting for user session"},
    {"late_beyond_grace",   7.0, 80.0, -1.0, 0, 0,       false, false, true, 70.0, 75.0, true, "Timed out waiting for user session"},
    {"early_exit_at_fork",  7.0, -1.0, 0.0,  1, 0,       false, false, true, -1,   5.0,  true, "exited with status 1"},
    // A concurrent waitpid(-1) reaper steals the login child's status (ECHILD for the
    // code under test). Fail-safe: losing the status must not mask anything — a unit that
    // never activates still warns at grace exhaustion, and a unit that activates in the
    // window still succeeds. (config.cpp itself has no waitpid(-1) — asserted below; the
    // init main loop does reap every child when it watches a distro init pid.)
    {"reaper_race_never_active",  7.0, -1.0, 10.0, 1, 0,  false, true, true, 70.0, 75.0, true, "Timed out waiting for user session"},
    {"reaper_race_active_13s",    7.0, 13.0, 10.0, 1, 0,  false, true, true, -1,   -1,   false, nullptr},
};

// ---------------- structural assertions on config.cpp ----------------
static std::string read_file(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
    {
        return "";
    }
    std::string out;
    char buf[65536];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        out.append(buf, n);
    }
    fclose(f);
    return out;
}

static bool str_contains(const std::string& text, std::string_view needle)
{
    return text.find(needle) != std::string::npos;
}

static void expect(bool cond, const char* what)
{
    if (!cond)
    {
        g_fail++;
    }
    printf("%-70s %s\n", what, cond ? "PASS" : "FAIL");
}

static void run_structural_tests(const std::string& path)
{
    std::string text = read_file(path);
    if (text.empty())
    {
        g_fail++;
        printf("could not read %s\n", path.c_str());
        return;
    }

    // Locate the definition (not the forward declaration): the definition is followed
    // by the try/catch body and contains "LoginSessionsLock.lock()".
    size_t begin = std::string::npos;
    size_t search = 0;
    for (;;)
    {
        begin = text.find("bool CreateLoginSession(", search);
        if (begin == std::string::npos)
        {
            break;
        }
        size_t lockpos = text.find("LoginSessionsLock.lock()", begin);
        size_t nextsig = text.find("bool CreateLoginSession(", begin + 10);
        if (lockpos != std::string::npos && (nextsig == std::string::npos || lockpos < nextsig))
        {
            break;
        }
        search = begin + 10;
    }
    size_t body_end = text.find("Config.BootInitTimeout + LoginSessionGraceTimeout", begin);
    if (body_end == std::string::npos)
    {
        body_end = text.size();
    }
    else
    {
        body_end += 80; // include the timeout expression itself in the body window
    }
    std::string body = begin == std::string::npos ? "" : text.substr(begin, body_end - begin);

    expect(begin != std::string::npos, "config.cpp contains CreateLoginSession()");
    expect(str_contains(body, "const int Result = forkpty(&LoginLeader, nullptr, nullptr, nullptr);"),
           "CreateLoginSession uses forkpty with the master fd in LoginLeader");
    expect(str_contains(body, "const pid_t LoginPid = Result;"),
           "CreateLoginSession captures the forkpty child pid (LoginPid)");
    expect(str_contains(body, "waitpid(LoginPid, &Status, WNOHANG) == LoginPid"),
           "waitpid() uses LoginPid (child pid), not LoginLeader");
    expect(!str_contains(body, "waitpid(LoginLeader, "),
           "waitpid() is never called with LoginLeader (the pty master fd)");
    expect(str_contains(body, "constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};"),
           "grace constant LoginSessionGraceTimeout = 60s exists");
    expect(str_contains(body, "Config.BootInitTimeout + LoginSessionGraceTimeout.count()"),
           "timeout combines BootInitTimeout + grace window");
    expect(str_contains(text.substr(0, begin), "#include <sys/wait.h>"),
           "<sys/wait.h> is included");

    // config.cpp runs no process-wide reaper that could race CreateLoginSession for the
    // login child's exit status (the multithreaded-waitpid(-1) concern). The init main
    // loop's waitpid(-1) reaper runs only when it watches a distro init pid through a
    // signalfd; command relay and shutdown reapers are in other processes.
    expect(!str_contains(text, "waitpid(-1"),
           "config.cpp contains no process-wide waitpid(-1) reaper");

    // Ordering inside the function: SIGCHLD switched to SIG_DFL before forkpty(), and the
    // PREVIOUS disposition saved/restored instead of hard-coding SIG_IGN. Restoring a
    // hard-coded SIG_IGN would clobber a SIG_DFL steady state (the init main loop's
    // signalfd SIGCHLD watcher).
    size_t sigdfl = body.find("signal(SIGCHLD, SIG_DFL);");
    size_t forkpty = body.find("forkpty(&LoginLeader");
    expect(sigdfl != std::string::npos && forkpty != std::string::npos && sigdfl < forkpty,
           "signal(SIGCHLD, SIG_DFL) precedes forkpty() (no early auto-reap of login child)");
    expect(str_contains(body, "const auto PreviousSigchldDisposition = signal(SIGCHLD, SIG_DFL);"),
           "previous SIGCHLD disposition is saved before switching to SIG_DFL");
    expect(str_contains(body, "signal(SIGCHLD, PreviousSigchldDisposition)"),
           "scope_exit restores the saved previous SIGCHLD disposition");
    expect(!str_contains(body, "signal(SIGCHLD, SIG_IGN)"),
           "no hard-coded SIG_IGN restore (would clobber a SIG_DFL steady state)");
}

int main(int argc, char** argv)
{
    std::string configPath = argc > 1 ? argv[1] : "src/linux/init/config.cpp";

    std::function<bool(uid_t)> production = [](uid_t uid) { return CreateLoginSession_Production(uid); };
    std::function<bool(uid_t)> legacy = [](uid_t uid) { return CreateLoginSession_Legacy(uid); };
    std::function<bool(uid_t)> waitpidOnFd = [](uid_t uid) { return CreateLoginSession_WaitpidOnFd(uid); };
    std::function<bool(uid_t)> sigdflAfterFork = [](uid_t uid) { return CreateLoginSession_SigDflAfterFork(uid); };

    printf("== decision logic: PRODUCTION CreateLoginSession (compiled from config.cpp) ==\n");
    for (auto& c : g_bootCases)
    {
        RunCase(c, "production", production, c.expect_warn_current, c.expect_waited_current_min,
                c.expect_waited_current_max, c.expect_log_current);
    }
    for (auto& c : g_edgeCases)
    {
        RunCase(c, "production", production, c.expect_warn_current, c.expect_waited_current_min,
                c.expect_waited_current_max, c.expect_log_current);
    }

    printf("\n== memoization: second call for the same uid returns immediately ==\n");
    {
        g_model = BootModel{6.41, 6.50, -1, 0, 0, false};
        RunOutcome out = RunIsolated([]() {
            wsl::linux::WslDistributionConfig Config;
            bool first = CreateLoginSession(Config, "user", 1000);
            double afterFirst = g_now_s;
            bool second = CreateLoginSession(Config, "user", 1000);
            double afterSecond = g_now_s;
            return first && second && afterSecond == afterFirst;
        });
        bool ok = out.ret == 1 && out.waited <= 1.0;
        if (!ok)
        {
            g_fail++;
        }
        printf("%-22s %-10s result=%-5s waited=%5.1fs (expect ok, <=1s) %s\n",
               "memoized_second_call",
               "production",
               out.ret == 1 ? "ok" : "FAIL",
               out.waited,
               ok ? "PASS" : "FAIL");
    }

    printf("\n== SIGCHLD disposition is preserved (save/restore, not hard-coded SIG_IGN) ==\n");
    {
        // Steady state SIG_DFL, e.g. a signalfd-based SIGCHLD watcher in the same process.
        // A hard-coded SIG_IGN restore would silently clobber this after the call.
        g_model = BootModel{6.41, 6.50, -1, 0, 0, false};
        RunOutcome out = RunIsolated([]() {
            g_sigchld_ignored = false; // modeled disposition before the call: SIG_DFL
            bool ret = CreateLoginSession_Production(1000);
            return ret && !g_sigchld_ignored; // still SIG_DFL after return
        });
        bool ok = out.ret == 1;
        if (!ok)
        {
            g_fail++;
        }
        printf("%-26s %-10s result=%-5s (expect SIG_DFL preserved) %s\n",
               "disposition_dfl_kept", "production", out.ret == 1 ? "ok" : "FAIL", ok ? "PASS" : "FAIL");
    }
    {
        // Steady state SIG_IGN (the interop-server startup disposition): restored to SIG_IGN.
        g_model = BootModel{6.41, 6.50, -1, 0, 0, false};
        RunOutcome out = RunIsolated([]() {
            bool ret = CreateLoginSession_Production(1000); // g_sigchld_ignored starts true
            return ret && g_sigchld_ignored;
        });
        bool ok = out.ret == 1;
        if (!ok)
        {
            g_fail++;
        }
        printf("%-26s %-10s result=%-5s (expect SIG_IGN restored) %s\n",
               "disposition_ign_kept", "production", out.ret == 1 ? "ok" : "FAIL", ok ? "PASS" : "FAIL");
    }

    printf("\n== decision logic: LEGACY baseline model (fixed BootInitTimeout) ==\n");
    for (auto& c : g_bootCases)
    {
        RunCase(c, "legacy", legacy, c.expect_warn_legacy, -1, -1, nullptr);
    }

    printf("\n== regression locks: historical bug shapes must stay detectable ==\n");
    {
        // waitpid(fd) shape: login_exit_1 must NOT fail fast (status never collected) -> ~70s.
        g_model = BootModel{7.0, -1.0, 10.0, 1, 0, false};
        RunOutcome out = RunIsolated([&]() { return waitpidOnFd(1000); });
        bool ok = out.ret == 0 && out.waited > 65.0;
        if (!ok)
        {
            g_fail++;
        }
        printf("%-26s %-10s waited=%5.1fs (expect >65s = fail-fast dead) %s\n",
               "bug_waitpid_on_fd", "bugshape", out.waited, ok ? "PASS" : "FAIL");
    }
    {
        // SIG_DFL-after-forkpty shape: child exits before SIG_DFL -> status auto-reaped
        // (waitpid -1/ECHILD) -> no fail-fast, full timeout.
        g_model = BootModel{7.0, -1.0, 0.0, 1, 0, false};
        RunOutcome out = RunIsolated([&]() { return sigdflAfterFork(1000); });
        bool ok = out.ret == 0 && out.waited > 65.0;
        if (!ok)
        {
            g_fail++;
        }
        printf("%-26s %-10s waited=%5.1fs (expect >65s = fail-fast dead) %s\n",
               "bug_sigdfl_after_fork", "bugshape", out.waited, ok ? "PASS" : "FAIL");
    }

    printf("\n== structural assertions on %s ==\n", configPath.c_str());
    run_structural_tests(configPath);

    printf("\n%s (failures=%d)\n", g_fail ? "SOME CHECKS FAILED" : "ALL CHECKS PASSED", g_fail);
    return g_fail ? 1 : 0;
}
