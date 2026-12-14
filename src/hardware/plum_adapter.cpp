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

void set_ring_trigger(const std::string& led_root, std::string_view trigger_name) {
    constexpr std::array<const char*, 3> colors{"red", "green", "blue"};
    for (const auto* color : colors) {
        for (int ring = 1; ring <= 3; ++ring) {
            const auto path = led_root + "/plum:" + color + ":ring" + std::to_string(ring) + "/trigger";
            const Fd trigger(::open(path.c_str(), O_WRONLY | O_CLOEXEC));
            if (trigger.get() >= 0) {
                (void)::write(trigger.get(), trigger_name.data(), trigger_name.size());
            }
        }
    }
}

// A closed child stdin pipe must not terminate the daemon. Block SIGPIPE only on this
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
    led_thread_ = std::thread([this] { animate_leds(); });
}

PlumAdapter::~PlumAdapter() {
    {
        std::lock_guard lock(led_mutex_);
        led_stop_ = true;
    }
    led_cv_.notify_all();
    if (led_thread_.joinable()) led_thread_.join();
    stop_playback();
    set_led(LedState::Off);
}

bool PlumAdapter::set_led(LedState state) {
    std::lock_guard lock(led_mutex_);
    if (state != LedState::Off) set_ring_trigger(led_root_, "none\n");
    current_led_ = state;
    led_cv_.notify_all();
    std::array<int, 3> rgb{};
    switch (state) {
    case LedState::Off: rgb = {0, 0, 0}; break;
    case LedState::Listening: rgb = {0, 180, 255}; break;
    case LedState::WaitingForDot: return true;
    case LedState::Speaking: rgb = {0, 120, 200}; break;
    case LedState::Unread: rgb = {255, 140, 0}; break;
    case LedState::Error: rgb = {255, 30, 0}; break;
    }
    const bool ok = write_leds({rgb, rgb, rgb}, state == LedState::Off);
    if (!ok) logger_.warn("hardware", "Failed to write Plum LEDs");
    return ok;
}

bool PlumAdapter::write_leds(const RingRgb& rings, bool restore_trigger) {
    constexpr std::array<const char*, 3> colors{"red", "green", "blue"};
    bool ok = true;
    for (std::size_t color = 0; color < colors.size(); ++color) {
        for (int ring = 1; ring <= 3; ++ring) {
            const auto led_path = led_root_ + "/plum:" + colors[color] + ":ring" + std::to_string(ring);
            std::ofstream brightness(led_path + "/brightness");
            brightness << rings[ring - 1][color] << '\n';
            brightness.close();
            if (!brightness) ok = false;
        }
    }
    if (restore_trigger) set_ring_trigger(led_root_, "led_ring_fb\n");
    return ok;
}

void PlumAdapter::animate_leds() {
    // Advance one ring every 180 ms, interpolating six frames for a smooth wave.
    constexpr RingRgb wave{{{180, 40, 255}, {20, 5, 45}, {70, 15, 130}}};
    constexpr int steps = 6;
    constexpr auto frame_interval = std::chrono::milliseconds(180 / steps);
    std::unique_lock lock(led_mutex_);
    while (!led_stop_) {
        led_cv_.wait(lock, [&] { return led_stop_ || current_led_ == LedState::WaitingForDot; });
        std::size_t phase = 0;
        int step = 0;
        bool warned = false;
        auto next_frame = std::chrono::steady_clock::now();
        while (!led_stop_ && current_led_ == LedState::WaitingForDot) {
            RingRgb rings{};
            for (std::size_t ring = 0; ring < rings.size(); ++ring) {
                const auto& from = wave[(ring + wave.size() - phase) % wave.size()];
                const auto& to = wave[(ring + wave.size() - (phase + 1)) % wave.size()];
                for (std::size_t color = 0; color < from.size(); ++color) {
                    rings[ring][color] = (from[color] * (steps - step) + to[color] * step) / steps;
                }
            }
            if (!write_leds(rings) && !warned) {
                logger_.warn("hardware", "Failed to write Plum LEDs");
                warned = true;
            }
            if (++step == steps) {
                step = 0;
                phase = (phase + 1) % wave.size();
            }
            next_frame += frame_interval;
            led_cv_.wait_until(lock, next_frame, [&] {
                return led_stop_ || current_led_ != LedState::WaitingForDot;
            });
        }
    }
}

bool PlumAdapter::is_muted() const { return muted_.load(); }

bool PlumAdapter::trigger_listening() {
    if (is_muted()) return false;
    std::lock_guard trigger_lock(trigger_mutex_);
    if (is_muted()) return false;
    int pipe_fds[2];
    if (::pipe(pipe_fds) < 0) return false;
    Fd input(pipe_fds[0]);
    Fd output(pipe_fds[1]);
    if (::fcntl(input.get(), F_SETFD, FD_CLOEXEC) < 0 ||
        ::fcntl(output.get(), F_SETFD, FD_CLOEXEC) < 0) return false;
    const auto child = ::fork();
    if (child == 0) {
        if (input.get() != STDIN_FILENO) {
            if (::dup2(input.get(), STDIN_FILENO) < 0) ::_exit(126);
            ::close(input.get());
        } else {
            if (::fcntl(STDIN_FILENO, F_SETFD, 0) < 0) ::_exit(126);
        }
        ::close(output.get());
        const int null_fd = ::open("/dev/null", O_WRONLY);
        if (null_fd < 0 || ::dup2(null_fd, STDOUT_FILENO) < 0 ||
            ::dup2(null_fd, STDERR_FILENO) < 0) ::_exit(126);
        if (null_fd > STDERR_FILENO) ::close(null_fd);
        char path[] = "/system/vendor/quasar/maind";
        char cli[] = "--cli";
        char library_path[] = "LD_LIBRARY_PATH=/system/vendor/quasar/libs";
        char search_path[] = "PATH=/usr/bin:/bin";
        char* argv[] = {path, cli, nullptr};
        char* envp[] = {library_path, search_path, nullptr};
        ::execve(path, argv, envp);
        ::_exit(127);
    }
    if (child < 0) return false;
    input.close();
    bool started = false;
    {
        PipeSignalGuard signals;
        const auto write_command = [&](const char* command) {
            if (!signals.valid()) return false;
            ssize_t written;
            do { written = ::write(output.get(), command, 2); } while (written < 0 && errno == EINTR);
            return written == 2;
        };
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        if (!is_muted()) started = write_command("s\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        (void)write_command("x\n");
        output.close();
    }
    int status = 0;
    const auto wait_for_exit = [&](int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (wait_child(child, status, WNOHANG) != 0) return true;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };
    if (!wait_for_exit(1500)) {
        ::kill(child, SIGTERM);
        if (!wait_for_exit(200)) {
            ::kill(child, SIGKILL);
            wait_child(child, status, 0);
        }
    }
    return started;
}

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
