#pragma once

#include "session/session.h"
#include "../protocol/gcrs.h"
#include "../protocol/render.h"

namespace gcrs {
constexpr char PASS_NAME[] = "GCRS Output";
class PreviewDisplay;

class RenderSession final : public ccl::Session {
 public:
  RenderSession(const ccl::DeviceInfo &device, uint32_t samples, bool calibration, bool viewport);
  void prepare(uint32_t samples, const RenderSettings &settings);
  bool stop_preview();
  using ccl::Session::is_session_thread_rendering;

  PreviewDisplay *display = nullptr; // owned by the Cycles path tracer
};

#ifdef _WIN32
int serve(uintptr_t control, uintptr_t mapping);
#else
int serve();
#endif
} // namespace gcrs
