#pragma once

#include <cstdint>

#ifdef _WIN32
// WinGDI may have been included by a host SDK before this protocol header.
#  undef ERROR
#endif

// Local little-endian ABI. The server inherits a connected control stream
// and a private shared mapping; it never listens for incoming connections.
namespace gcrs {
constexpr int CONTROL_FD = 3;
constexpr int FRAME_FD = 4;
constexpr uint32_t MAGIC = 0x53524347;
constexpr uint32_t VERSION = 8;
constexpr uint32_t REUSE_BAKE_SCENE = 1;
constexpr uint32_t MAX_SAMPLES = 65536;
constexpr uint32_t CPU = 1;
constexpr uint32_t METAL = 2;
constexpr uint32_t CUDA = 3;
constexpr uint32_t OPTIX = 4;

enum class Type : uint32_t {
    HELLO = 1, CAPABILITIES, DEVICE, READY, RENDER, STARTED, PROGRESS, PAUSE, PAUSED,
    RESUME, RESUMED, CANCEL, CANCELED, FINISHED, FAILED, SHUTDOWN, BYE, ERROR,
    // VIEWPORT uploads a snapshot; VIEW_CAMERA updates only its settings and camera.
    // PREVIEW lends bottom-up linear RGBA16F at device * bytes until CONSUMED or cancellation.
    VIEWPORT, PREVIEW, CONSUMED, VIEW_CAMERA,
    // Full snapshot followed by BakeTarget table. FINISHED returns linear RGBAF with coverage.
    LIGHTMAP, FULL_DIFFUSE, FULL_COMBINED, DIRECTIONAL, SHADOWMASK, PROBES,
    STILL_CAMERA // Same scene and film settings; update pose for the next cubemap face.
};

// Fixed size records, native little endian, zero-filled reserved fields.
struct Message {
    uint32_t magic = MAGIC;
    uint32_t version = VERSION;
    uint64_t session = 0;
    uint64_t job = 0;
    uint64_t scene = 1; // 1 = calibration, otherwise edited scene root ID.
    uint64_t revision = 1;
    Type type = Type::HELLO;
    uint32_t payload_size = 208;
    uint32_t device = 0; // Backend ID, or shared slot 0/1 on PREVIEW replies.
    uint32_t samples = 0;
    uint32_t progress = 0; // 0..10000 in replies; REUSE_BAKE_SCENE on compact bake requests.
    uint32_t bytes = 0; // RENDER transfers the snapshot buffer; FINISHED returns it as RGBA32F.
    char text[192] = {}; // DEVICE description or failure reason, NUL terminated.
};
static_assert(sizeof(Message) == 256);

inline bool valid(const Message &m, uint64_t session) {
    return m.magic == MAGIC && m.version == VERSION && m.session == session && session != 0 &&
           m.scene && m.revision && m.payload_size == 208 && m.text[191] == 0;
}
} // namespace gcrs
