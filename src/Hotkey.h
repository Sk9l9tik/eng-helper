#ifndef __HOTKEY__
#define __HOTKEY__

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <vector>

// Shift held alone, read from the keyboards in /dev/input: on Wayland a window
// without focus gets no keys, and a bind of the compositor fires on a capital
// letter being typed too. Shift counts only if no other key is down when it is
// pressed and none is pressed while it is held. Needs read access to
// /dev/input/event*: the `input` group.
class ShiftHold {
public:
  // `on_hold` is called from the thread running run()
  ShiftHold(std::chrono::milliseconds hold, std::function<void()> on_hold)
      : hold_(hold), on_hold_(std::move(on_hold)) {}

  ~ShiftHold() {
    for (const Device& d : devices_)
      close(d.fd);
  }

  // Whether a Shift is down now; may be called from any thread
  bool shift_down() const { return shift_down_; }

  // Watches the keyboards forever; plugged in ones are picked up within
  // kRescan
  [[noreturn]] void run() {
    using Clock = std::chrono::steady_clock;
    auto rescan_at = Clock::now();
    for (;;) {
      const auto now = Clock::now();
      if (now >= rescan_at) {
        scan();
        rescan_at = now + kRescan;
      }
      if (deadline_ && now >= *deadline_) {
        deadline_.reset();
        on_hold_();
      }

      auto until = rescan_at;
      if (deadline_ && *deadline_ < until)
        until = *deadline_;
      const int timeout = std::max<int>(
          0, std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now())
                 .count());

      std::vector<pollfd> fds;
      for (const Device& d : devices_)
        fds.push_back({d.fd, POLLIN, 0});
      if (poll(fds.data(), fds.size(), timeout) <= 0)
        continue;
      for (size_t i = fds.size(); i-- > 0;) {
        if (fds[i].revents & POLLIN && read_events(fds[i].fd))
          continue;
        if (fds[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
          // unplugged
          close(devices_[i].fd);
          devices_.erase(devices_.begin() + i);
        }
      }
    }
  }

private:
  struct Device {
    std::string path;
    int fd;
  };
  static constexpr auto kRescan = std::chrono::seconds(2);

  // Opens the keyboards not open yet: devices with letter keys and Shift
  void scan() {
    bool denied = false;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/dev/input", ec)) {
      const std::string path = e.path();
      if (e.path().filename().string().rfind("event", 0) != 0 ||
          std::any_of(devices_.begin(), devices_.end(),
                      [&](const Device& d) { return d.path == path; }) ||
          skipped_.count(path))
        continue;
      const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0) {
        denied |= errno == EACCES;
        continue;
      }
      unsigned char keys[KEY_MAX / 8 + 1] = {};
      auto has = [&](int key) { return keys[key / 8] & (1 << (key % 8)); };
      if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0 &&
          has(KEY_A) && has(KEY_LEFTSHIFT)) {
        devices_.push_back({path, fd});
      } else {
        close(fd);
        skipped_.insert(path);
      }
    }
    if (devices_.empty() && denied && !warned_) {
      warned_ = true;
      std::cerr << "EngHelper: no access to the keyboards in /dev/input, the "
                   "Shift hotkey does not work. Add yourself to the input "
                   "group: sudo usermod -aG input $USER, then log in again\n";
    }
  }

  // false if the device is gone
  bool read_events(int fd) {
    input_event ev[64];
    for (;;) {
      const ssize_t n = read(fd, ev, sizeof(ev));
      if (n < 0)
        return errno == EAGAIN || errno == EINTR;
      if (n == 0)
        return false;
      for (ssize_t i = 0; i < n / ssize_t(sizeof(input_event)); ++i)
        if (ev[i].type == EV_KEY)
          on_key(ev[i].code, ev[i].value);
    }
  }

  // value: 1 pressed, 0 released, 2 autorepeat
  void on_key(int code, int value) {
    if (value == 2)
      return;
    const bool shift = code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT;
    if (!shift) {
      if (value)
        held_.insert(code);
      else
        held_.erase(code);
      // Shift + a letter: a capital is being typed
      deadline_.reset();
      return;
    }
    if (value) {
      shift_down_ = true;
      if (shifts_++ == 0 && held_.empty())
        deadline_ = std::chrono::steady_clock::now() + hold_;
    } else if (shifts_ > 0 && --shifts_ == 0) {
      shift_down_ = false;
      deadline_.reset();
    }
  }

  std::chrono::milliseconds hold_;
  std::function<void()> on_hold_;
  std::vector<Device> devices_;
  // not keyboards: not opened again at every scan
  std::set<std::string> skipped_;
  bool warned_ = false;

  int shifts_ = 0;              // Shift keys down
  std::atomic<bool> shift_down_ = false;
  std::set<int> held_;          // other keys down
  std::optional<std::chrono::steady_clock::time_point> deadline_;
};

#endif // __HOTKEY__
