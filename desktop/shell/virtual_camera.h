#pragma once
#if defined(__linux__)
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "video.h"

namespace kp::desk {

// One producer (the decoder) and a single replaceable picture for the output thread.
class VirtualCamera {
public:
  ~VirtualCamera();
  std::string status(bool enabled);
  bool enabled() const { return _enabled.load(std::memory_order_relaxed); }
  void rate(double fps);
  // If the recorder took the original, share its read-only buffer. Otherwise swap for a spare.
  void keep(const Frame &f, PictureBuffer &storage, const PictureBuffer &original);

private:
  struct Picture {
    PictureBuffer data;
    std::shared_ptr<const PictureLayer> layer;
  };
  void run();
  void report(const std::string &text);
  std::atomic<bool> _enabled{false};
  std::atomic<int> _fps1000{0};
  std::mutex _mutex;
  std::condition_variable _wake;
  bool _stop = false;
  int _width = 0, _height = 0;
  Picture _latest;
  std::vector<PictureBuffer> _pool;
  std::string _status;
  std::thread _thread;
};

void pack_yuyv(const uint8_t *nv12, int width, int height, uint8_t *out);

}  // namespace kp::desk
#endif
