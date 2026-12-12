#include "hardware/plum_adapter.hpp"

#ifdef __linux__

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace dot_station::hardware {
namespace {

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { close(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    void close() { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } }
private:
    int fd_;
};

// A closed aplay pipe must not terminate the daemon. Block SIGPIPE only on this
// writer thread, consume a newly generated signal, then restore its old mask.
class PipeSignalGuard {
public:
    PipeSignalGuard() {
        ::sigemptyset(&blocked_);
        ::sigaddset(&blocked_, SIGPIPE);
        valid_ = ::pthread_sigmask(SIG_BLOCK, &blocked_, &previous_) == 0;
        sigset_t pending;
        was_pending_ = ::sigpending(&pending) == 0 && ::sigismember(&pending, SIGPIPE) == 1;
    }
    ~PipeSignalGuard() {
        if (!valid_) return;
        if (!was_pending_) {
            const timespec zero{};
            while (::sigtimedwait(&blocked_, nullptr, &zero) < 0 && errno == EINTR) {}
        }
        ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
    bool valid() const { return valid_; }
private:
    sigset_t blocked_{};
    sigset_t previous_{};
    bool valid_ = false;
    bool was_pending_ = false;
};

void read_mute(int fd, std::atomic<bool>& muted) {
    constexpr auto bits_per_word = sizeof(unsigned long) * 8;
    std::array<unsigned long, (SW_MAX / bits_per_word) + 1> switches{};
    if (fd >= 0 && ::ioctl(fd, EVIOCGSW(sizeof(switches)), switches.data()) >= 0) {
        muted.store((switches[SW_MUTE_DEVICE / bits_per_word] &
                     (1UL << (SW_MUTE_DEVICE % bits_per_word))) != 0);
    }
}

pid_t wait_child(pid_t pid, int& status, int options) {
    pid_t result;
    do { result = ::waitpid(pid, &status, options); } while (result < 0 && errno == EINTR);
    return result;
}

} // namespace

PlumAdapter::PlumAdapter(core::Logger& logger, int double_tap_window_ms,
                         std::string led_root, std::string aplay_path)
    : logger_(logger), double_tap_(double_tap_window_ms), led_root_(std::move(led_root)),
      aplay_path_(std::move(aplay_path)) {
    const Fd mute(::open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    read_mute(mute.get(), muted_);
}

PlumAdapter::~PlumAdapter() {
    stop_playback();
    set_led(LedState::Off);
}

bool PlumAdapter::set_led(LedState state) {
    std::array<int, 3> rgb{};
    switch (state) {
    case LedState::Off: rgb = {0, 0, 0}; break;
    case LedState::Listening: rgb = {0, 180, 255}; break;
    case LedState::WaitingForDot: rgb = {140, 60, 255}; break;
    case LedState::Speaking: rgb = {0, 120, 200}; break;
    case LedState::Unread: rgb = {255, 140, 0}; break;
    case LedState::Error: rgb = {255, 30, 0}; break;
    }
    constexpr std::array<const char*, 3> colors{"red", "green", "blue"};
    bool ok = true;
    for (std::size_t color = 0; color < colors.size(); ++color) {
        for (int ring = 1; ring <= 3; ++ring) {
            std::ofstream brightness(led_root_ + "/plum:" + colors[color] + ":ring" +
                                     std::to_string(ring) + "/brightness");
            brightness << rgb[color] << '\n';
            brightness.close();
            if (!brightness) ok = false;
        }
    }
    if (!ok) logger_.warn("hardware", "Failed to write Plum LEDs");
    return ok;
}

bool PlumAdapter::is_muted() const { return muted_.load(); }

bool PlumAdapter::play_wav(std::string_view wav_bytes) {
    std::lock_guard playback_lock(playback_mutex_);
    stop_playback();
    int pipe_fds[2];
    if (::pipe(pipe_fds) < 0) return false;
    Fd input(pipe_fds[0]);
    Fd output(pipe_fds[1]);
    if (::fcntl(input.get(), F_SETFD, FD_CLOEXEC) < 0 ||
        ::fcntl(output.get(), F_SETFD, FD_CLOEXEC) < 0 ||
        ::fcntl(output.get(), F_SETFL, O_NONBLOCK) < 0) return false;
    pid_t child;
    {
        std::lock_guard pid_lock(pid_mutex_);
        child = ::fork();
        if (child == 0) {
            ::close(output.get());
            if (input.get() != STDIN_FILENO) {
                if (::dup2(input.get(), STDIN_FILENO) < 0) ::_exit(126);
                ::close(input.get());
            } else {
                if (::fcntl(STDIN_FILENO, F_SETFD, 0) < 0) ::_exit(126);
            }
            ::execl(aplay_path_.c_str(), "aplay", "-q", "-D", "default", "-t", "wav", "-",
                    static_cast<char*>(nullptr));
            ::_exit(127);
        }
        if (child < 0) return false;
        pid_ = child;
    }
    input.close();
    bool ok = true;
    {
        PipeSignalGuard signals;
        ok = signals.valid();
        while (ok && !wav_bytes.empty()) {
            {
                std::lock_guard pid_lock(pid_mutex_);
                if (pid_ != child) { ok = false; break; }
            }
            const auto written = ::write(output.get(), wav_bytes.data(), wav_bytes.size());
            if (written > 0) wav_bytes.remove_prefix(static_cast<std::size_t>(written));
            else if (written < 0 && errno == EINTR) continue;
            else if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd writable{output.get(), POLLOUT, 0};
                if (::poll(&writable, 1, 50) < 0 && errno != EINTR) ok = false;
            } else { // Includes EPIPE after aplay exits or stop_playback interrupts it.
                ok = false;
            }
        }
    }
    output.close();
    if (!ok) {
        stop_playback();
        logger_.warn("hardware", "WAV playback interrupted or pipe write failed");
        return false;
    }
    // Never hold pid_mutex_ across a blocking wait: stop_playback must be able to
    // terminate playback while aplay drains the last buffered audio.
    for (;;) {
        {
            std::lock_guard pid_lock(pid_mutex_);
            if (pid_ != child) return false;
            int status = 0;
            const auto result = wait_child(child, status, WNOHANG);
            if (result != 0) {
                pid_ = -1;
                return result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void PlumAdapter::stop_playback() {
    std::lock_guard pid_lock(pid_mutex_);
    if (pid_ <= 0) return;
    ::kill(pid_, SIGTERM);
    int status = 0;
    wait_child(pid_, status, 0);
    pid_ = -1;
}

void PlumAdapter::poll_input_events(const std::function<void()>& on_double_tap,
                                   const std::function<bool()>& stop_requested) {
    const Fd mute(::open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    const Fd taps(::open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    read_mute(mute.get(), muted_);
    std::array<pollfd, 2> events{{{mute.get(), POLLIN, 0}, {taps.get(), POLLIN, 0}}};
    while (!stop_requested()) {
        const auto ready = ::poll(events.data(), events.size(), 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            logger_.warn("hardware", "Input polling failed");
            return;
        }
        // Process mute changes before taps so a newly muted device cannot listen.
        for (std::size_t index = 0; index < events.size(); ++index) {
            auto& source = events[index];
            if (source.revents & (POLLERR | POLLHUP | POLLNVAL)) { source.fd = -1; continue; }
            if (!(source.revents & POLLIN)) continue;
            input_event event{};
            while (!stop_requested()) {
                const auto count = ::read(source.fd, &event, sizeof(event));
                if (count < 0 && errno == EINTR) continue;
                if (count != sizeof(event)) break;
                if (index == 0 && event.type == EV_SW && event.code == SW_MUTE_DEVICE) {
                    muted_.store(event.value != 0);
                } else if (index == 0 && event.type == EV_SYN && event.code == SYN_DROPPED) {
                    read_mute(source.fd, muted_);
                } else if (index == 1 && event.type == EV_KEY && event.value == 1) {
                    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    if (double_tap_.on_tap(now_ms) && on_double_tap) on_double_tap();
                }
            }
        }
    }
}

} // namespace dot_station::hardware

#endif // __linux__
