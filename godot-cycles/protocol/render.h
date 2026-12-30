#pragma once

#include <cstdint>

namespace gcrs {
// One selected output per job. All results use top-down linear RGBA32F.
enum class Output : uint32_t {
    Combined, DiffuseDirect, DiffuseIndirect, GlossyDirect, GlossyIndirect,
    TransmissionDirect, TransmissionIndirect, Emission, Environment, AO,
    Depth, Normal, Position, ObjectID, MaterialID, DenoisingAlbedo, DenoisingNormal, Count
};
constexpr uint32_t MAX_DIMENSION = 4096;
constexpr uint32_t MAX_FRAME_BYTES = MAX_DIMENSION * MAX_DIMENSION * 4 * sizeof(float);
struct RenderSettings {
    uint32_t width = 1920, height = 1080;
    Output output = Output::Combined;
    uint32_t bounces = 12;
    uint32_t denoise = 1, transparent = 0;
    float noise_threshold = 0.01f; // 0 disables adaptive sampling
    uint32_t keep_width = 0; // Camera3D aspect policy

    bool operator==(const RenderSettings &other) const {
        return width == other.width && height == other.height && output == other.output &&
               bounces == other.bounces && denoise == other.denoise && transparent == other.transparent &&
               noise_threshold == other.noise_threshold && keep_width == other.keep_width;
    }
    bool valid() const {
        return width && height && width <= MAX_DIMENSION && height <= MAX_DIMENSION &&
               output < Output::Count && bounces <= 128 && denoise <= 1 && transparent <= 1 &&
               noise_threshold >= 0 && noise_threshold <= 1 && keep_width <= 1;
    }
    uint32_t frame_bytes() const { return width * height * 4 * sizeof(float); }
};
constexpr RenderSettings CALIBRATION = {128, 128, Output::Combined, 4, 0, 0, 0, 0};
} // namespace gcrs
