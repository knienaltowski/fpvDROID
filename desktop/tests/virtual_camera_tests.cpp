#include "checks.h"
#if defined(__linux__)
#include <fcntl.h>
#include <linux/videodev2.h>
#include <unistd.h>
#include "shell/virtual_camera.h"

using namespace kp;
using namespace kp::desk;
using namespace std::chrono_literals;

// A private stand-in for the loopback driver. Never touch the user's camera in a test.
namespace {
constexpr int camera = 987654;
std::atomic<int> width{0}, height{0}, rate{0}, frames{0}, first{0}, opened{0};
template<class F> bool soon(F condition) {
  for (int i = 0; i < 200; ++i) {
    if (condition()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return false;
}
}
extern "C" int __wrap_open(const char *path, int, ...) {
  if (std::strcmp(path, "/dev/video10")) return -1;
  ++opened;
  return camera;
}
extern "C" int __wrap_close(int fd) {
  if (fd != camera) return -1;
  --opened;
  return 0;
}
extern "C" int __wrap_ioctl(int fd, unsigned long request, void *arg) {
  if (fd != camera) return -1;
  if (request == VIDIOC_QUERYCAP) {
    auto &cap = *static_cast<v4l2_capability *>(arg);
    std::memcpy(cap.card, "fpvDROID", 9);
    cap.capabilities = V4L2_CAP_VIDEO_OUTPUT;
  } else if (request == VIDIOC_S_FMT) {
    auto &p = static_cast<v4l2_format *>(arg)->fmt.pix;
    if (p.pixelformat != V4L2_PIX_FMT_YUYV) return -1;
    width = int(p.width);
    height = int(p.height);
  } else if (request == VIDIOC_S_PARM) {
    rate = int(static_cast<v4l2_streamparm *>(arg)->parm.output.timeperframe.denominator);
  } else return -1;
  return 0;
}
extern "C" ssize_t __wrap_write(int fd, const void *buf, size_t count) {
  if (fd != camera || count != size_t(width) * height * 2) return -1;
  first = *static_cast<const uint8_t *>(buf);
  ++frames;
  return static_cast<ssize_t>(count);
}

int main() {
  const uint8_t src[] = {1,2,3,4,5,6,7,8,11,12,13,14};
  uint8_t dst[16]{};
  pack_yuyv(src, 2, 4, dst);
  const uint8_t expected[] = {1,11,2,12,3,11,4,12,5,13,6,14,7,13,8,14};
  CHECK(!std::memcmp(dst, expected, sizeof dst));
  VirtualCamera c;
  CHECK(!c.enabled());
  c.status(true);
  CHECK(soon([] { return frames >= 3; }));
  CHECK(width == 720 && height == 484 && rate == 59940 && first == 16);
  c.rate(59.94);
  PictureBuffer storage = std::make_shared<std::vector<uint8_t>>(32*4*4, 0);
  CHECK(soon([&] {
    const auto original = storage;
    const Frame f{storage->data(), 32, 4, 0, 4};
    c.keep(f, storage, original);
    return width == 32 && c.status(true).find("32x4") != std::string::npos;
  }));
  CHECK(first == 16 && width == 32 && rate == 59940);
  c.rate(50);
  auto overlay = std::make_shared<PictureLayer>(64, 4);
  overlay->draw(0, 4, [](uint8_t *p, int, int) { std::memset(p, 255, 64*4*4); });
  const auto recorded = std::make_shared<std::vector<uint8_t>>(64*4*4, 0);
  storage = std::make_shared<std::vector<uint8_t>>(64*4*4, 0);
  CHECK(soon([&] {
    Frame f{recorded->data(), 64, 4, 0, 4};
    f.layer = overlay;
    c.keep(f, storage, recorded);
    return first == 235 && width == 64 && rate == 50000;
  }));
  CHECK(soon([] { return first == 16; }));
  CHECK(width == 64 && height == 4 && rate == 50000 && opened == 1);
  const int count = frames;
  CHECK(soon([] { return first == 16; }));
  CHECK(soon([&] { return frames >= count + 2; }));
  CHECK(soon([&] {
    Frame f{recorded->data(), 64, 4, 0, 4};
    f.layer = overlay;
    c.keep(f, storage, recorded);
    return first == 235;
  }));
  c.status(false);
  CHECK(soon([] { return opened == 0; }));
  return done("virtual_camera");
}
#else
int main() { return 77; }
#endif
