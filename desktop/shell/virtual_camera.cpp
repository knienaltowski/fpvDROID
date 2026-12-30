#include "virtual_camera.h"
#if defined(__linux__)
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <cmath>
#include <cstdio>
#include <utility>
#include "log.h"
#include "record/clip_picture.h"

namespace kp::desk {
namespace {
using namespace std::chrono_literals;
constexpr char device[] = "/dev/video10";

struct Output {
  int fd = -1;
  int w = 0, h = 0, rate = 0;
  ~Output() { reset(); }
  void reset() {
    if (fd >= 0) ::close(std::exchange(fd, -1));
    w = h = rate = 0;
  }
  std::string setup(int width, int height, int fps1000) {
    if (fd < 0) {
      fd = ::open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
      if (fd < 0) return std::string(device) + ": " + std::strerror(errno);
      v4l2_capability cap{};
      if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0 ||
          std::strncmp(reinterpret_cast<const char *>(cap.card), "fpvDROID", sizeof cap.card) != 0 ||
          !((cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities) & V4L2_CAP_VIDEO_OUTPUT))
        return "Expected the fpvDROID loopback camera on /dev/video10";
    }
    if (!width || !height || !fps1000) return {};
    if (w != width || h != height) {
      v4l2_format format{};
      format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
      auto &p = format.fmt.pix;
      p.width = width;
      p.height = height;
      p.pixelformat = V4L2_PIX_FMT_YUYV;
      p.field = V4L2_FIELD_NONE;
      p.colorspace = height >= 720 ? V4L2_COLORSPACE_REC709 : V4L2_COLORSPACE_SMPTE170M;
      p.bytesperline = width * 2;
      p.sizeimage = p.bytesperline * height;
      if (ioctl(fd, VIDIOC_S_FMT, &format) < 0) return std::string("Format: ") + std::strerror(errno);
      if (int(p.width) != width || int(p.height) != height || p.pixelformat != V4L2_PIX_FMT_YUYV ||
          int(p.bytesperline) != width * 2 || int(p.sizeimage) != width * height * 2)
        return "Camera format busy. Reconnect the viewer.";
      w = width;
      h = height;
      rate = 0;
    }
    if (rate != fps1000) {
      v4l2_streamparm param{};
      param.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
      param.parm.output.timeperframe = {1000, static_cast<unsigned>(fps1000)};
      if (ioctl(fd, VIDIOC_S_PARM, &param) < 0) return std::string("Frame rate: ") + std::strerror(errno);
      rate = fps1000;
    }
    return {};
  }
};
}  // namespace

// ClipPicture supplies limited-range NV12, including the decoder's OSD. Repeat each chroma row twice.
void pack_yuyv(const uint8_t *nv12, int width, int height, uint8_t *out) {
  const auto *uv = nv12 + width * height;
  for (int y = 0; y < height; ++y) {
    const auto *row = uv + (y / 2) * width;
    for (int x = 0; x < width; ++x) {
      *out++ = *nv12++;
      *out++ = row[x];
    }
  }
}

VirtualCamera::~VirtualCamera() {
  {
    std::lock_guard lock(_mutex);
    _stop = true;
  }
  _wake.notify_one();
  if (_thread.joinable()) _thread.join();
}

std::string VirtualCamera::status(bool on) {
  std::lock_guard lock(_mutex);
  if (_enabled.exchange(on) != on) {
    if (on && !_thread.joinable()) _thread = std::thread([this] { run(); });
    _status.clear();
    _latest = {};
    _wake.notify_one();
  }
  return _status;
}

void VirtualCamera::rate(double fps) {
  if (fps > 0 && fps <= 240) _fps1000 = int(std::lround(fps * 1000));
}

void VirtualCamera::keep(const Frame &f, PictureBuffer &storage, const PictureBuffer &original) {
  std::unique_lock lock(_mutex, std::try_to_lock);
  if (!lock || !enabled() || f.width <= 0 || f.height <= 0 || ((f.width | f.height) & 1)) return;
  if (_width != f.width || _height != f.height) {
    _width = f.width;
    _height = f.height;
    _latest = {};
    _wake.notify_one();
    return;
  }
  if (storage == original) {
    // The decoder may still need the previous picture for the lower rows of its strips.
    const auto spare = std::find_if(_pool.begin(), _pool.end(), [&](const auto &p) {
      return p.use_count() == 1 && p->size() == storage->size();
    });
    if (spare == _pool.end()) return;
    spare->swap(storage);
  }
  _latest = {original, f.layer};
  _wake.notify_one();
}

void VirtualCamera::report(const std::string &text) {
  {
    std::lock_guard lock(_mutex);
    if (_status == text) return;
    _status = text;
  }
  KP_LOGI("camera: %s", text.c_str());
}

void VirtualCamera::run() {
  using Clock = std::chrono::steady_clock;
  // Advertise the decoder's NTSC format before the first signal. Keep the last mode across dropouts.
  constexpr auto loss = 120ms;
  auto deadline = Clock::time_point{};
  int rate = 59940;
  bool black = false;
  Output output;
  std::vector<uint8_t> nv12, yuyv;
  std::unique_ptr<ClipPicture> convert;
  int w = 0, h = 0;
  std::unique_lock lock(_mutex);
  while (!_stop) {
    if (!enabled()) {
      _pool.clear();
      _width = _height = w = h = 0;
      deadline = {};
      black = false;
      lock.unlock();
      output.reset();
      convert.reset();
      lock.lock();
      _wake.wait(lock, [&] { return _stop || enabled(); });
      continue;
    }
    if (!_width) {
      _width = 720;
      _height = 484;
    }
    const int width = _width, height = _height;
    if (width && (width != w || height != h)) {
      lock.unlock();
      w = width;
      h = height;
      const size_t pixels = size_t(w) * h;
      std::vector<PictureBuffer> pool;
      for (int i = 0; i < 3; ++i) pool.push_back(std::make_shared<std::vector<uint8_t>>(pixels * 4));
      nv12.resize(pixels * 3 / 2);
      yuyv.resize(pixels * 2);
      black = false;
      convert = std::make_unique<ClipPicture>(w, h, w, h, h >= 720);
      lock.lock();
      _pool.swap(pool);
      continue;
    }
    Picture picture = std::exchange(_latest, {});
    lock.unlock();
    const auto now = Clock::now();
    if (picture.data) {
      if (const int fps = _fps1000.load()) rate = fps;
      deadline = now + loss;
    } else {
      const auto period = std::chrono::nanoseconds(1000000000000LL / rate);
      if (!black) {
        // Limited-range YUYV: black luma, neutral chroma. Reuse this buffer until video returns.
        for (size_t i = 0; i < yuyv.size(); i += 2) {
          yuyv[i] = 16;
          yuyv[i + 1] = 128;
        }
      }
      deadline = deadline + period > now ? deadline + period : now + period;
    }
    black = !picture.data;
    auto error = output.setup(w, h, rate);
    if (error.empty()) {
      if (!black) {
        convert->make(picture.data->data(), picture.layer, nv12.data());
        pack_yuyv(nv12.data(), w, h, yuyv.data());
      }
      if (enabled()) {
        const auto written = ::write(output.fd, yuyv.data(), yuyv.size());
        if (written == static_cast<ssize_t>(yuyv.size())) {
          char text[100];
          std::snprintf(text, sizeof text, "%s · %dx%d · %.2f fps · YUYV%s", device, w, h, rate / 1000.,
                        black ? " · No signal" : "");
          report(text);
        } else if (written >= 0 || (errno != EAGAIN && errno != EINTR)) {
          error = written < 0 ? std::strerror(errno) : "Incomplete camera write";
        }
      }
    }
    if (!error.empty()) {
      report(error);
      output.reset();
    }
    lock.lock();
    if (!error.empty()) _wake.wait_for(lock, 1s, [&] { return _stop || !enabled(); });
    else _wake.wait_until(lock, deadline, [&] {
      return _stop || !enabled() || _latest.data || w != _width || h != _height;
    });
  }
}
}  // namespace kp::desk
#endif
