#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <string>

#include "engine/core/log.h"
#include "engine/fs/vfs.h"
#include "engine/render/scene_renderer.h"

namespace pt {
namespace {

constexpr uint32_t kShadowAtlasSize = SceneRenderer::kShadowAtlasSize;
constexpr uint32_t kShadowTile = SceneRenderer::kShadowTile;

glm::mat4 ReverseZPerspective(float fov_y, float aspect, float near_plane) {
    const float f = 1.0f / std::tan(fov_y * 0.5f);
    glm::mat4 p(0.0f);
    p[0][0] = f / aspect;
    p[1][1] = -f;
    p[2][3] = -1.0f;
    p[3][2] = near_plane;
    return p;
}

glm::mat4 SpotShadowProjection(float fov_y, float near_plane, float far_plane) {
    glm::mat4 p = ReverseZPerspective(fov_y, 1.0f, near_plane);
    p[2][2] = near_plane / (far_plane - near_plane);
    p[3][2] = near_plane * far_plane / (far_plane - near_plane);
    return p;
}

glm::mat4 FoxView(const glm::mat4& gl_view) {
    return glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 1.0f, -1.0f)) * gl_view;
}

/* The original uses no polygon offset; its spot shadows move the receiver along the view's z by viewBias instead (0xDC07F0). */
bool ShadowLegacy() {
    static const bool legacy = [] {
        const char* s = std::getenv("PT_SHADOW_LEGACY");
#ifdef PT_SWITCH
        // the raster depth bias is on by default on the Switch (without it spot shadows self-shadow in diagonal bands on walls); =0 turns it off
        return !s || std::string_view(s) != "0";
#else
        return s && std::string_view(s) == "1";
#endif
    }();
    return legacy;
}

void ExtractPlanes(const glm::mat4& vp, glm::vec4 planes[6]) {
    const glm::mat4 m = glm::transpose(vp);
    planes[0] = m[3] + m[0];
    planes[1] = m[3] - m[0];
    planes[2] = m[3] + m[1];
    planes[3] = m[3] - m[1];
    planes[4] = m[3] - m[2];
    planes[5] = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    for (int i = 0; i < 5; ++i) {
        const float len = glm::length(glm::vec3(planes[i]));
        if (len > 0.0f) {
            planes[i] /= len;
        }
    }
}

struct OrientedBox {
    glm::vec3 center{0.0f};
    glm::vec3 axes[3] = {glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f)};
    glm::vec3 half{0.0f};
};

OrientedBox BoxFromMatrix(const glm::mat4& box) {
    OrientedBox o;
    o.center = glm::vec3(box[3]);
    for (int i = 0; i < 3; ++i) {
        const glm::vec3 c(box[i]);
        o.half[i] = glm::length(c);
        o.axes[i] = o.half[i] > 1.0e-12f ? c / o.half[i] : o.axes[i];
    }
    return o;
}

bool BoxesOverlap(const OrientedBox& a, const OrientedBox& b) {
    float r[3][3];
    float abs_r[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r[i][j] = glm::dot(a.axes[i], b.axes[j]);
            abs_r[i][j] = std::abs(r[i][j]) + 1.0e-6f;
        }
    }
    const glm::vec3 d = b.center - a.center;
    const float t[3] = {glm::dot(d, a.axes[0]), glm::dot(d, a.axes[1]), glm::dot(d, a.axes[2])};
    for (int i = 0; i < 3; ++i) {
        if (std::abs(t[i]) > a.half[i] + b.half[0] * abs_r[i][0] + b.half[1] * abs_r[i][1] + b.half[2] * abs_r[i][2]) {
            return false;
        }
    }
    for (int j = 0; j < 3; ++j) {
        if (std::abs(t[0] * r[0][j] + t[1] * r[1][j] + t[2] * r[2][j]) >
            a.half[0] * abs_r[0][j] + a.half[1] * abs_r[1][j] + a.half[2] * abs_r[2][j] + b.half[j]) {
            return false;
        }
    }
    for (int i = 0; i < 3; ++i) {
        const int i1 = (i + 1) % 3;
        const int i2 = (i + 2) % 3;
        for (int j = 0; j < 3; ++j) {
            const int j1 = (j + 1) % 3;
            const int j2 = (j + 2) % 3;
            const float ra = a.half[i1] * abs_r[i2][j] + a.half[i2] * abs_r[i1][j];
            const float rb = b.half[j1] * abs_r[i][j2] + b.half[j2] * abs_r[i][j1];
            if (std::abs(t[i2] * r[i1][j] - t[i1] * r[i2][j]) > ra + rb) {
                return false;
            }
        }
    }
    return true;
}

bool PointInBox(const glm::vec3& p, const OrientedBox& b) {
    const glm::vec3 d = p - b.center;
    float sq = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float out = std::max(std::abs(glm::dot(d, b.axes[i])) - b.half[i], 0.0f);
        sq += out * out;
    }
    return sq < 1.0e-6f;
}

glm::vec3 LightLodScales(const SceneLight& l, const glm::vec3& at, const glm::vec3& eye, const glm::vec3& forward, float p00) {
    float level = -1.0f;
    if (l.lod.x != 0.0f || l.lod.y != 0.0f) {
        level = l.cast_shadow ? 0.0f : 1.0f;
        const float depth = std::max(glm::dot(at - eye, forward), 1.0e-10f);
        const float size = 100.0f * p00 * l.lod.z / depth;
        if (size < l.lod.x) {
            const float span = l.lod.y - l.lod.x;
            const float t = (size - l.lod.x) / (std::abs(span) > 1.0e-6f ? span : -1.0e-6f);
            const float t2 = t * t;
            const float a = l.lod.w > 0.5f ? 0.1f : 1.0f / 3.0f;
            const float b = l.lod.w > 0.5f ? 0.55f : 2.0f / 3.0f;
            const float fine = t2 < a ? t2 / a : (t2 < b ? (t2 - a) / (b - a) + 1.0f : (t2 - b) / (1.0f - b) + 2.0f);
            level = std::min(std::max(fine, level), 3.0f);
        }
    }
    if (level < 0.0f) {
        return glm::vec3(1.0f, 1.0f, 1.0f);
    }
    return glm::vec3(std::clamp(2.0f - level, 0.0f, 1.0f), std::clamp(3.0f - level, 0.0f, 1.0f), std::clamp(1.0f - level, 0.0f, 1.0f));
}

glm::vec3 AnyPerpendicular(const glm::vec3& d) {
    return std::abs(d.y) < 0.95f ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
}

bool BoxOccluded(const glm::vec3& lo, const glm::vec3& hi, const glm::vec3& eye, const SceneOccluder& o) {
    const glm::vec3 n = glm::cross(o.points[1] - o.points[0], o.points[2] - o.points[0]);
    float side = glm::dot(n, eye - o.points[0]);
    if (std::abs(side) < 1.0e-6f || (o.one_sided && side < 0.0f)) {
        return false;
    }
    glm::vec4 planes[8];
    planes[0] = glm::vec4(side > 0.0f ? -n : n, 0.0f);
    planes[0].w = -glm::dot(glm::vec3(planes[0]), o.points[0]);
    glm::vec3 centre(0.0f);
    for (uint32_t i = 0; i < o.count; ++i) {
        centre += o.points[i] / static_cast<float>(o.count);
    }
    for (uint32_t i = 0; i < o.count; ++i) {
        glm::vec3 m = glm::cross(o.points[i] - eye, o.points[(i + 1) % o.count] - eye);
        m = glm::dot(m, centre - eye) < 0.0f ? -m : m;
        planes[i + 1] = glm::vec4(m, -glm::dot(m, eye));
    }
    for (uint32_t i = 0; i <= o.count; ++i) {
        const glm::vec3 p = glm::vec3(planes[i]);
        const glm::vec3 worst(p.x > 0.0f ? lo.x : hi.x, p.y > 0.0f ? lo.y : hi.y, p.z > 0.0f ? lo.z : hi.z);
        if (glm::dot(p, worst) + planes[i].w < 0.0f) {
            return false;
        }
    }
    return true;
}

bool SphereInPlanes(const glm::vec3& c, float r, const glm::vec4* planes) {
    for (int i = 0; i < 5; ++i) {
        if (glm::dot(glm::vec3(planes[i]), c) + planes[i].w < -r) {
            return false;
        }
    }
    return true;
}

bool BoxInPlanes(const glm::vec3& c, const glm::vec3& h, const glm::vec4* planes) {
    for (int i = 0; i < 4; ++i) {
        const glm::vec3 n = glm::vec3(planes[i]);
        if (glm::dot(n, c) + planes[i].w < -glm::dot(glm::abs(n), h)) {
            return false;
        }
    }
    return true;
}

LightBox LightGridBox(const SceneLight& l) {
    LightBox box{l.position - glm::vec3(l.outer_range), l.position + glm::vec3(l.outer_range)};
    if (l.type != LightType::Spot) {
        return box;
    }
    const float u = std::clamp(std::acos(std::clamp(l.cos_outer, -1.0f, 1.0f)), 1.0e-10f, glm::half_pi<float>());
    const float r = l.outer_range / std::cos(u * 0.5f);
    const glm::vec3 z = glm::normalize(l.direction);
    const glm::vec3 y = glm::normalize(l.up);
    const glm::vec3 x = glm::cross(y, z);
    box = {l.position, l.position};
    const auto add = [&](const glm::vec3& p) {
        box.lo = glm::min(box.lo, p);
        box.hi = glm::max(box.hi, p);
    };
    add(l.position + r * z);
    constexpr float t = 0.41421356f;
    constexpr glm::vec2 kCorners[8] = {{1.0f, t}, {t, 1.0f}, {-t, 1.0f}, {-1.0f, t}, {-1.0f, -t}, {-t, -1.0f}, {t, -1.0f}, {1.0f, -t}};
    for (const glm::vec2& c : kCorners) {
        add(l.position + r * std::sin(u) * (c.x * x + c.y * y) + r * std::cos(u) * z);
    }
    if (l.has_area) {
        const glm::mat3 m(l.area_world);
        const glm::vec3 half = glm::abs(m[0]) + glm::abs(m[1]) + glm::abs(m[2]);
        box.lo = glm::max(box.lo, glm::vec3(l.area_world[3]) - half);
        box.hi = glm::min(box.hi, glm::vec3(l.area_world[3]) + half);
    }
    return box;
}

float LightScore(const SceneLight& l, const glm::vec3& center, float radius, float& cone) {
    const glm::vec3 to = center - l.position;
    const float dist = glm::length(to);
    cone = 1.0f;
    if (l.type == LightType::Spot) {
        const float cos_a = dist > 1.0e-6f ? glm::dot(glm::normalize(l.direction), to / dist) : 1.0f;
        cone = std::pow(std::clamp((cos_a - l.cos_outer) * l.inv_cone_range, 0.0f, 1.0f), 2.7182817f);
    }
    const float d = std::max(dist, l.inner_range);
    const float reach = l.outer_range + radius;
    const float falloff = 1.0f / std::max(d * d, 1.0e-12f) - d * d / std::max(reach * reach * reach * reach, 1.0e-12f);
    return glm::length(l.intensity) * cone * falloff;
}

}

static uint32_t TargetTexelBytes(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16;
    default:
        return 4;
    }
}

static float HalfToFloat(uint16_t bits) {    const uint32_t sign = static_cast<uint32_t>(bits & 0x8000u) << 16;
    const uint32_t exponent = (bits >> 10) & 0x1Fu;
    const uint32_t mantissa = bits & 0x3FFu;
    uint32_t value = 0;
    if (exponent == 0) {
        if (mantissa != 0) {
            uint32_t m = mantissa;
            uint32_t e = 113;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                --e;
            }
            value = sign | (e << 23) | ((m & 0x3FFu) << 13);
        } else {
            value = sign;
        }
    } else if (exponent == 0x1Fu) {
        value = sign | 0x7F800000u | (mantissa << 13);
    } else {
        value = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &value, sizeof(out));
    return out;
}

bool SceneRenderer::Visible(const Draw& draw, const glm::vec4* planes) const {
    return !planes || (SphereInPlanes(draw.center, draw.radius, planes) && BoxInPlanes(draw.center, draw.half, planes));
}

bool SceneRenderer::Visible(const Draw& draw, const ViewSetup& view) const {
    return ((draw.hidden_views | draw.occluded_views) & view.view_bit) == 0 && Visible(draw, view.planes) &&
           (view.crop.extent.width == 0 || Visible(draw, view.crop_planes));
}

void SceneRenderer::CropToView(VkCommandBuffer cmd, const ViewSetup& view, uint32_t divisor) {
    if (view.crop.extent.width == 0 || view.crop.extent.height == 0) {
        return;
    }
    const VkRect2D area{{view.crop.offset.x / static_cast<int32_t>(divisor), view.crop.offset.y / static_cast<int32_t>(divisor)},
                        {(view.crop.extent.width + divisor - 1) / divisor, (view.crop.extent.height + divisor - 1) / divisor}};
    vkCmdSetScissor(cmd, 0, 1, &area);
}

// The part of the mirror's square capture that forward.frag can read for the mirror: the box around its corners, plus what the passes in between
// read around a pixel (light_resolve.frag: up to 7 pixels away, the next block of the quarter-size probes; the filtered fetch: 1), out to steps
// of 8 pixels, which the half and quarter-size passes share. 0x0 when a corner is not in front of the capture's eye.
VkRect2D SceneRenderer::MirrorOutline(const SceneMirror& mirror, const glm::mat4& view_projection, uint32_t size) {
    glm::vec2 lo(1.0e30f);
    glm::vec2 hi(-1.0e30f);
    const glm::mat4 to_clip = view_projection * mirror.transform;
    for (int corner = 0; corner < 8; ++corner) {
        const glm::vec3 local((corner & 1) ? mirror.mesh->bounds_max.x : mirror.mesh->bounds_min.x,
                              (corner & 2) ? mirror.mesh->bounds_max.y : mirror.mesh->bounds_min.y,
                              (corner & 4) ? mirror.mesh->bounds_max.z : mirror.mesh->bounds_min.z);
        const glm::vec4 clip = to_clip * glm::vec4(local, 1.0f);
        if (!(clip.w > 1.0e-4f)) {
            return VkRect2D{};
        }
        const glm::vec2 pixel = (glm::vec2(clip.x, clip.y) / clip.w * 0.5f + 0.5f) * static_cast<float>(size);
        lo = glm::min(lo, pixel);
        hi = glm::max(hi, pixel);
    }
    constexpr float kReach = 10.0f;
    const float limit = static_cast<float>(size);
    const auto down = [&](float v) { return static_cast<int32_t>(std::clamp(v - kReach, 0.0f, limit)) / 8 * 8; };
    const auto up = [&](float v) { return std::min((static_cast<int32_t>(std::ceil(std::clamp(v + kReach, 0.0f, limit))) + 7) / 8 * 8, static_cast<int32_t>(size)); };
    const VkOffset2D from{down(lo.x), down(lo.y)};
    const VkOffset2D to{up(hi.x), up(hi.y)};
    if (to.x <= from.x || to.y <= from.y) {
        return VkRect2D{};
    }
    return VkRect2D{from, {static_cast<uint32_t>(to.x - from.x), static_cast<uint32_t>(to.y - from.y)}};
}

// The mirror is drawn under occlusion queries (RecordForward). When none of its pixels was on screen two frames ago (a closed door, a wall), its
// reflection, the costly part, is left out: the mirror shows its last capture, as it does when the scripts stop the captures. The answer holds
// around the place it was asked from, so looking away and back does not start a new capture, and walking into the room does.
bool SceneRenderer::MirrorHidden(const SceneMirror& mirror, const glm::vec3& eye) const {
    static const bool off = std::getenv("PT_MIRROR_SIGHT") != nullptr && std::atoi(std::getenv("PT_MIRROR_SIGHT")) == 0;
    return toggles.mirror_sight && !off && !mirror_sight_.visible && mirror_sight_.mesh == mirror.mesh && mirror_sight_.transform == mirror.transform &&
           glm::distance(mirror_sight_.eye, eye) < 1.0f && mirror_stale_.valid && mirror_stale_.mesh == mirror.mesh &&
           mirror_stale_.transform == mirror.transform;
}

void SceneRenderer::ReadMirrorSight(FrameSlot& slot) {
    if (slot.mirror_asked == 0) {
        return;
    }
    uint64_t samples[kMirrorQueries] = {};
    const VkResult result = vkGetQueryPoolResults(device_, slot.mirror_queries, 0, slot.mirror_asked, sizeof(samples), samples, sizeof(uint64_t),
                                                  VK_QUERY_RESULT_64_BIT);
    mirror_sight_ = slot.mirror_from;
    mirror_sight_.visible = result != VK_SUCCESS || std::any_of(std::begin(samples), std::end(samples), [](uint64_t s) { return s != 0; });
    slot.mirror_asked = 0;
}

void SceneRenderer::PrepareFrame(const Camera& camera, const std::vector<DrawItem>& items, const SceneLighting& lighting) {
    camera_ = camera;
    view_count_ = 0;
    light_count_ = 0;
    probe_count_ = 0;
    draws_.clear();
    skin_matrices_.clear();
    light_sources_.clear();
    light_boxes_.clear();
    const float aspect = static_cast<float>(output_extent_.width) / static_cast<float>(output_extent_.height);
    const glm::mat4 unjittered = camera.Projection(aspect);
    glm::mat4 projection = unjittered;
    if (up_.enabled) {
        projection[2][0] -= up_.jitter_ndc.x;
        projection[2][1] -= up_.jitter_ndc.y;
    }
    // TAA: a Halton (2, 3) sub-pixel jitter over 8 frames, in the main view only (the same projection tweak the upscalers use)
    static const bool env_taa = [] {
        const char* e = std::getenv("PT_TAA");
        return e && std::atoi(e) != 0;
    }();
    static bool env_taa_applied = false;
    if (!env_taa_applied) {
        env_taa_applied = true;
        if (env_taa) toggles.taa = true;
        if (const char* e = std::getenv("PT_SMAA"); e && std::atoi(e) != 0) toggles.smaa = true;
    }
    taa_active_ = toggles.taa && !up_.enabled && (debug_view == DebugView::Lit || debug_view == DebugView::Ambient) && extent_.width > 0 &&
                  extent_.width == output_extent_.width && extent_.height == output_extent_.height;
    if (static bool logged = false; toggles.taa && !logged) {
        logged = true;
        LogInfo("taa: active {} (upscaler {} view {} extent {}x{} output {}x{})", taa_active_, up_.enabled, static_cast<int>(debug_view), extent_.width,
                extent_.height, output_extent_.width, output_extent_.height);
    }
    taa_jitter_ndc_ = glm::vec2(0.0f);
    if (taa_active_) {
        auto halton = [](uint32_t i, uint32_t base) {
            float f = 1.0f, r = 0.0f;
            for (++i; i > 0; i /= base) {
                f /= static_cast<float>(base);
                r += f * static_cast<float>(i % base);
            }
            return r;
        };
        const glm::vec2 pixels(halton(taa_index_, 2) - 0.5f, halton(taa_index_, 3) - 0.5f);
        taa_index_ = (taa_index_ + 1) % 8;
        taa_jitter_ndc_ = 2.0f * pixels / glm::vec2(static_cast<float>(extent_.width), static_cast<float>(extent_.height));
        projection[2][0] -= taa_jitter_ndc_.x;
        projection[2][1] -= taa_jitter_ndc_.y;
    }
    const glm::mat4 gl_view = camera.View();
    const float time = static_cast<float>(frame_counter_) / 60.0f;

    auto add_view = [&](const glm::mat4& proj, const glm::mat4& gview, const glm::vec3& eye, const glm::vec4& clip) {
        gpu::View& v = frame_->views[view_count_];
        v.view_projection = proj * gview;
        v.view = FoxView(gview);
        v.inv_view = glm::inverse(v.view);
        v.projection_param = glm::vec4(1.0f / proj[0][0], 1.0f / proj[1][1], camera.near_plane, 0.0f);
        v.exposure = glm::vec4(exposure_, 1.0f / std::max(exposure_, 1.0e-12f), ev_, time);
        v.viewport = glm::vec4(extent_.width, extent_.height, 1.0f / extent_.width, 1.0f / extent_.height);
        v.eye = glm::vec4(eye, 0.0f);
        v.clip_plane = clip;
        v.shadow = glm::vec4(0.0f);
        static const float shadow_rotate = std::getenv("PT_SHADOW_ROTATE") ? 1.0f : 0.0f;
        v.jitter = up_.enabled ? glm::vec4(up_.jitter_ndc, up_.mip_bias, shadow_rotate) : glm::vec4(0.0f);
        v.jitter.z += graphics.texture_detail==0?1.0f:graphics.texture_detail==2?-.5f:0.0f;
        v.temporal = glm::vec4(0.0f);
        v.dominant_light = glm::vec4(glm::mat3(v.view) * glm::vec3(0.0f, 1.0f, 0.0f), 1.0f);
        return view_count_++;
    };
    main_view_ = ViewSetup{};
    main_view_.index = add_view(projection, gl_view, camera.position, glm::vec4(0.0f));
    if (taa_active_) frame_->views[main_view_.index].jitter.x = taa_jitter_ndc_.x, frame_->views[main_view_.index].jitter.y = taa_jitter_ndc_.y;
    main_view_.view = gl_view;
    main_view_.projection = projection;
    main_view_.eye = camera.position;
    ExtractPlanes(frame_->views[main_view_.index].view_projection, main_view_.planes);
    const glm::vec4 dominant_light(glm::mat3(frame_->views[main_view_.index].view) * glm::vec3(dominant_.out), dominant_.out.w);
    frame_->views[main_view_.index].dominant_light = dominant_light;
    if (static const bool log = std::getenv("PT_DOMINANT_LOG") != nullptr; log) {
        LogInfo("dominant light: view space ({:.4f} {:.4f} {:.4f} {:.4f})", dominant_light.x, dominant_light.y, dominant_light.z, dominant_light.w);
    }
    static const bool fixed_dither = std::getenv("PT_UPSCALE_FIXED_DITHER") != nullptr;
    if (up_.enabled && !fixed_dither) {
        static constexpr glm::vec2 kTaps[4] = {{1.0f, 1.0f}, {-1.0f, -1.0f}, {1.0f, -1.0f}, {-1.0f, 1.0f}};
        frame_->views[main_view_.index].temporal =
            glm::vec4(static_cast<float>((frame_counter_ * 39u) & 63u), kTaps[frame_counter_ & 3u], 1.0f);
    }
    motion_view_ = add_view(projection, gl_view, camera.position, glm::vec4(0.0f));
    if (taa_active_) frame_->views[motion_view_].jitter.x = taa_jitter_ndc_.x, frame_->views[motion_view_].jitter.y = taa_jitter_ndc_.y;
    frame_->views[motion_view_].dominant_light = dominant_light;
    frame_->views[motion_view_].view_projection = previous_view_projection_;
    post_view_ = main_view_.index;
    if (up_.enabled) {
        post_view_ = add_view(unjittered, gl_view, camera.position, glm::vec4(0.0f));
        gpu::View& post = frame_->views[post_view_];
        post.viewport = glm::vec4(output_extent_.width, output_extent_.height, 1.0f / output_extent_.width, 1.0f / output_extent_.height);
        post.jitter = glm::vec4(0.0f);
        post.dominant_light = dominant_light;
    }

    DrawPairKeys pair_keys;
    for (const DrawItem& item : items) {
        if (!item.mesh) {
            continue;
        }
        const GpuMesh& mesh = *item.mesh;
        const glm::vec3 local_center = (mesh.bounds_min + mesh.bounds_max) * 0.5f;
        float local_radius = glm::length(mesh.bounds_max - mesh.bounds_min) * 0.5f;
        uint32_t skin_base = gpu::kInvalid;
        if (!item.skin.empty() && mesh.skinned && skin_matrices_.size() + item.skin.size() <= gpu::kMaxSkinMatrices) {
            skin_base = static_cast<uint32_t>(skin_matrices_.size());
            skin_matrices_.insert(skin_matrices_.end(), item.skin.begin(), item.skin.end());
            local_radius = local_radius * 1.5f + 0.5f;
        }
        uint64_t skin_hash = 0;
        if (skin_base != gpu::kInvalid) {
            // 64-bit words, FNV-1a style: cheap enough per skinned item and frame
            const uint64_t* words = reinterpret_cast<const uint64_t*>(item.skin.data());
            const size_t count = item.skin.size() * sizeof(glm::mat4) / sizeof(uint64_t);
            skin_hash = 1469598103934665603ull ^ count;
            for (size_t k = 0; k < count; ++k) {
                skin_hash = (skin_hash ^ words[k]) * 1099511628211ull;
            }
        }
        const uint64_t key = pair_keys.Next(item);
        MotionHistory& next = motion_history_next_[key];
        next.transform = item.transform;
        next.skin.assign(item.skin.begin(), item.skin.end());
        uint32_t previous_model = gpu::kInvalid;
        uint32_t previous_skin = gpu::kInvalid;
        if (auto it = motion_history_.find(key); motion_history_valid_ && it != motion_history_.end()) {
            const MotionHistory& h = it->second;
            const bool skinned = skin_base != gpu::kInvalid && h.skin.size() == item.skin.size();
            const bool posed = skinned && std::memcmp(h.skin.data(), item.skin.data(), h.skin.size() * sizeof(glm::mat4)) != 0;
            const bool moved = h.transform != item.transform && glm::distance(glm::vec3(h.transform[3]), glm::vec3(item.transform[3])) < 1.0f;
            const size_t need = 1 + (posed ? h.skin.size() : 0);
            if ((posed || moved) && skin_matrices_.size() + need <= gpu::kMaxSkinMatrices) {
                previous_model = static_cast<uint32_t>(skin_matrices_.size());
                skin_matrices_.push_back(h.transform);
                if (posed) {
                    previous_skin = static_cast<uint32_t>(skin_matrices_.size());
                    skin_matrices_.insert(skin_matrices_.end(), h.skin.begin(), h.skin.end());
                } else if (skinned) {
                    previous_skin = skin_base;
                }
            }
        }
        glm::vec3 posed_lo{0.0f};
        glm::vec3 posed_hi{0.0f};
        const bool posed_box =
            previous_model != gpu::kInvalid && PartialShadows() && PosedBox(mesh, item, skin_base != gpu::kInvalid, posed_lo, posed_hi);
        const float scale = std::max({glm::length(glm::vec3(item.transform[0])), glm::length(glm::vec3(item.transform[1])),
                                      glm::length(glm::vec3(item.transform[2]))});
        const glm::vec3 center = glm::vec3(item.transform * glm::vec4(local_center, 1.0f));
        const bool masked = item.hidden_meshes.any();
        if (static const char* exclude = std::getenv("PT_DRAW_EXCLUDE"); exclude && mesh.name.find(exclude) != std::string::npos) {
            continue;
        }
        for (size_t i = 0; i < mesh.submeshes.size(); ++i) {
            const SubMesh& sub = mesh.submeshes[i];
            if (masked && i < kMaxHiddenMeshes && item.hidden_meshes[i]) {
                continue;
            }
            static const std::vector<std::pair<std::string, size_t>> exclude_meshes = [] {
                std::vector<std::pair<std::string, size_t>> out;
                if (const char* v = std::getenv("PT_DRAW_EXCLUDE_MESH")) {
                    std::string s(v);
                    size_t start = 0;
                    while (start < s.size()) {
                        const size_t end = std::min(s.find(',', start), s.size());
                        const std::string part = s.substr(start, end - start);
                        const size_t colon = part.rfind(':');
                        if (colon != std::string::npos) {
                            out.emplace_back(part.substr(0, colon), static_cast<size_t>(std::strtoul(part.c_str() + colon + 1, nullptr, 10)));
                        }
                        start = end + 1;
                    }
                }
                return out;
            }();
            bool excluded_mesh = false;
            for (const auto& [text, index] : exclude_meshes) {
                excluded_mesh = excluded_mesh || (index == i && mesh.name.find(text) != std::string::npos);
            }
            if (excluded_mesh) {
                continue;
            }
            Draw d;
            d.mesh = item.mesh;
            d.sub = &sub;
            d.transform = item.transform;
            d.tint = item.tint;
            d.material = item.material_override >= 0 ? static_cast<uint32_t>(item.material_override) : sub.material;
            d.skin_base = skin_base;
            d.skin_hash = skin_hash;
            d.previous_model = previous_model;
            d.previous_skin = previous_skin;
            d.center = d.mesh_center = center;
            d.radius = d.mesh_radius = local_radius * scale;
            d.half = glm::vec3(d.radius);
            // A model is often a whole house by material: each piece has bounds of its own. Not when posed (the bones move it out of them) or when
            // its material waves (mesh.vert).
            static const bool whole_bounds = std::getenv("PT_PIECE_BOUNDS") != nullptr && std::atoi(std::getenv("PT_PIECE_BOUNDS")) == 0;
            if (toggles.piece_bounds && !whole_bounds && skin_base == gpu::kInvalid && sub.bounds_min.x <= sub.bounds_max.x &&
                (textures_->MaterialFlags(d.material) & gpu::kMatNormalWave) == 0) {
                const glm::vec3 half = (sub.bounds_max - sub.bounds_min) * 0.5f;
                const glm::mat3 m(item.transform);
                d.center = glm::vec3(item.transform * glm::vec4((sub.bounds_min + sub.bounds_max) * 0.5f, 1.0f));
                d.half = glm::abs(m[0]) * half.x + glm::abs(m[1]) * half.y + glm::abs(m[2]) * half.z;
                d.radius = std::min(glm::length(half) * scale, glm::length(d.half));
            }
            d.hidden_views = item.hidden_views;
            d.posed_box = posed_box;
            d.posed_lo = posed_lo;
            d.posed_hi = posed_hi;
            draws_.push_back(d);
        }
    }
    motion_history_.swap(motion_history_next_);
    motion_history_next_.clear();
    if (dump_requested_) {
        for (const Draw& d : draws_) {
            if (glm::distance(d.center, camera.position) < d.radius + 0.3f) {
                LogInfo("near draw: {} submesh {} pass {} kind {} hidden {:#x} centre ({:.2f} {:.2f} {:.2f}) radius {:.2f} distance {:.2f}",
                        d.mesh->name, static_cast<int>(d.sub - d.mesh->submeshes.data()), static_cast<int>(d.sub->pass), static_cast<int>(d.sub->kind),
                        d.hidden_views, d.center.x, d.center.y, d.center.z, d.radius, glm::distance(d.center, camera.position));
            }
        }
    }
    if (lighting.mirror_capture) {
        for (Draw& d : draws_) {
            for (const SceneMirror& mirror : lighting.mirrors) {
                if (d.mesh == mirror.mesh && d.transform == mirror.transform) {
                    d.hidden_views |= 2u;
                    d.mirror_glass = true;
                }
            }
        }
    }

    mirror_active_ = false;
    mirror_stale_active_ = false;
    mirror_in_front_ = false;
    mirror_temporal_enabled_ = up_.enabled && !std::getenv("PT_MIRROR_TEMPORAL_OFF");
    mirrors_.clear();
    static const bool trace_active = std::getenv("PT_MIRROR_TRACE") != nullptr;
    if (trace_active) {
        static bool last_active = false;
        static size_t last_count = 0;
        if (lighting.mirror_capture != last_active || lighting.mirrors.size() != last_count) {
            last_active = lighting.mirror_capture;
            last_count = lighting.mirrors.size();
            LogInfo("mirror trace: capture wanted {} mirrors {} toggles.mirrors {} cam ({:.3f} {:.3f} {:.3f})", lighting.mirror_capture,
                    lighting.mirrors.size(), toggles.mirrors, camera.position.x, camera.position.y, camera.position.z);
        }
    }
    if (toggles.mirrors && lighting.mirror_capture) {
        const SceneMirror* nearest = nullptr;
        float nearest_distance = 0.0f;
        for (const SceneMirror& mirror : lighting.mirrors) {
            const float distance = glm::length(glm::vec3(mirror.transform[3]) - camera.position);
            if (mirror.mesh && (!nearest || distance < nearest_distance)) {
                nearest = &mirror;
                nearest_distance = distance;
            }
        }
        for (const SceneMirror& mirror : lighting.mirrors) {
            if (&mirror != nearest) {
                continue;
            }
            const glm::vec3 extent = mirror.mesh->bounds_max - mirror.mesh->bounds_min;
            int axis = 0;
            if (extent.y < extent[axis]) {
                axis = 1;
            }
            if (extent.z < extent[axis]) {
                axis = 2;
            }
            glm::vec3 local_normal(0.0f);
            local_normal[axis] = 1.0f;
            const glm::vec3 local_center = (mirror.mesh->bounds_min + mirror.mesh->bounds_max) * 0.5f;
            const glm::vec3 center = glm::vec3(mirror.transform * glm::vec4(local_center, 1.0f));
            glm::vec3 normal = glm::normalize(glm::mat3(glm::transpose(glm::inverse(mirror.transform))) * local_normal);
            if (glm::dot(normal, camera.position - center) < 0.0f) {
                normal = -normal;
            }
            const float distance = glm::length(camera.position - center);
            const float radius = glm::length(extent) * 0.5f;
            const float facing = glm::dot(normal, camera.position - center);
            static const bool trace_mirror = std::getenv("PT_MIRROR_TRACE") != nullptr;
            if (trace_mirror) {
                LogInfo("mirror trace: candidate at ({:.3f} {:.3f} {:.3f}) normal ({:.3f} {:.3f} {:.3f}) distance {:.3f} radius {:.3f} facing {:.4f} "
                        "in_planes {} capture {}",
                        center.x, center.y, center.z, normal.x, normal.y, normal.z, distance, radius, facing,
                        SphereInPlanes(center, radius, main_view_.planes), distance <= 12.0f && SphereInPlanes(center, radius, main_view_.planes) &&
                                                                          facing >= 0.01f);
            }
            if (distance > 12.0f || !SphereInPlanes(center, radius, main_view_.planes) || facing < 0.01f) {
                continue;
            }
            mirror_in_front_ = true;
            if (MirrorHidden(mirror, camera.position)) {
                continue;
            }
            const glm::vec3 origin = glm::vec3(mirror.transform[3]);
            const float side = glm::dot(normal, camera.position - origin);
            glm::vec3 eye = camera.position - 2.0f * side * normal;
            float eye_distance = glm::length(eye - origin);
            const float clamp_distance = lighting.mirror_high ? 5.5f : 0.5f;
            if (eye_distance > clamp_distance) {
                eye = origin + (eye - origin) * (clamp_distance / eye_distance);
                eye_distance = clamp_distance;
            }
            float corner_radius = 0.0f;
            const int ua = (axis + 1) % 3;
            const int va = (axis + 2) % 3;
            for (int corner = 0; corner < 4; ++corner) {
                glm::vec3 local = local_center;
                local[ua] = (corner & 1) ? mirror.mesh->bounds_max[ua] : mirror.mesh->bounds_min[ua];
                local[va] = (corner & 2) ? mirror.mesh->bounds_max[va] : mirror.mesh->bounds_min[va];
                corner_radius = std::max(corner_radius, glm::length(glm::vec3(mirror.transform * glm::vec4(local, 1.0f)) - center));
            }
            const glm::vec3 look = glm::normalize(origin - eye);
            const glm::vec3 up = std::abs(look.y) < 0.99f ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(0.0f, 0.0f, 1.0f);
            const glm::mat4 capture_view = glm::lookAt(eye, origin, up);
            const float f = eye_distance / std::max(corner_radius, 1.0e-3f);
            glm::mat4 capture_projection(0.0f);
            capture_projection[0][0] = f;
            capture_projection[1][1] = -f;
            capture_projection[2][3] = -1.0f;
            capture_projection[3][2] = eye_distance;
            const uint32_t size = std::min({lighting.mirror_high ? 512u : 128u, extent_.width, extent_.height});
            mirror_current_view_projection_ = capture_projection * capture_view;
            mirror_stale_ = MirrorStale{true, mirror.mesh, mirror.transform, capture_projection, capture_view, eye, eye_distance, size};
            glm::vec2 capture_jitter(0.0f);
            if (mirror_temporal_enabled_) {
                capture_jitter = 2.0f * up_.jitter_pixels / static_cast<float>(size);
                capture_projection[2][0] -= capture_jitter.x;
                capture_projection[2][1] -= capture_jitter.y;
            }
            mirror_view_ = ViewSetup{};
            mirror_view_.index = add_view(capture_projection, capture_view, eye, glm::vec4(0.0f));
            gpu::View& capture = frame_->views[mirror_view_.index];
            capture.viewport = glm::vec4(static_cast<float>(size), static_cast<float>(size), 1.0f / size, 1.0f / size);
            capture.jitter = glm::vec4(capture_jitter, 0.0f, 0.0f);
            if (mirror_temporal_enabled_) {
                capture.temporal = frame_->views[main_view_.index].temporal;
            }
            capture.projection_param.z = eye_distance;
            mirror_view_.area = VkExtent2D{size, size};
            static const bool crop_off = std::getenv("PT_MIRROR_CROP") != nullptr && std::atoi(std::getenv("PT_MIRROR_CROP")) == 0;
            if (toggles.mirror_crop && !crop_off && !mirror_temporal_enabled_) {
                mirror_view_.crop = MirrorOutline(mirror, mirror_current_view_projection_, size);
                const VkRect2D& crop = mirror_view_.crop;
                if (crop.extent.width != 0) {
                    const float side = static_cast<float>(size);
                    const glm::vec2 lo = glm::vec2(static_cast<float>(crop.offset.x), static_cast<float>(crop.offset.y)) * 2.0f / side - 1.0f;
                    const glm::vec2 span = glm::vec2(static_cast<float>(crop.extent.width), static_cast<float>(crop.extent.height)) * 2.0f / side;
                    glm::mat4 fit(1.0f);  // the crop to the whole of clip space
                    fit[0][0] = 2.0f / span.x;
                    fit[1][1] = 2.0f / span.y;
                    fit[3][0] = -1.0f - lo.x * fit[0][0];
                    fit[3][1] = -1.0f - lo.y * fit[1][1];
                    ExtractPlanes(fit * mirror_current_view_projection_, mirror_view_.crop_planes);
                }
            }
            mirror_view_.view_bit = 2;
            mirror_view_.view = capture_view;
            mirror_view_.projection = capture_projection;
            mirror_view_.eye = eye;
            frame_->mirror = glm::vec4(static_cast<float>(mirror_view_.index), static_cast<float>(size), 0.0f, 0.0f);
            ExtractPlanes(frame_->views[mirror_view_.index].view_projection, mirror_view_.planes);
            mirror_active_ = true;
            mirrors_.push_back(&mirror);
            if (trace_active) {
                LogInfo("mirror trace: capture on view {} eye ({:.3f} {:.3f} {:.3f}) distance {:.3f} corner {:.3f} size {}", mirror_view_.index, eye.x,
                        eye.y, eye.z, eye_distance, corner_radius, size);
            }
            break;
        }
    }
    if (!mirror_active_ && toggles.mirrors && mirror_stale_.valid && view_count_ < gpu::kMaxViews) {
        const uint32_t index = add_view(mirror_stale_.projection, mirror_stale_.view, mirror_stale_.eye, glm::vec4(0.0f));
        gpu::View& stale = frame_->views[index];
        const float size = static_cast<float>(mirror_stale_.size);
        stale.viewport = glm::vec4(size, size, 1.0f / size, 1.0f / size);
        stale.jitter = glm::vec4(0.0f);
        stale.projection_param.z = mirror_stale_.near_distance;
        frame_->mirror = glm::vec4(static_cast<float>(index), size, 0.0f, 0.0f);
        mirror_stale_active_ = true;
        if (trace_active) {
            static bool last_stale = false;
            if (!last_stale) {
                LogInfo("mirror trace: no capture, the mirror keeps the last one (view {} size {})", index, mirror_stale_.size);
            }
            last_stale = true;
        }
    }

    static const bool legacy_cull = [] {
        const char* s = std::getenv("PT_LIGHT_CULL_LEGACY");
        return s && std::string_view(s) == "1";
    }();
    legacy_light_cull_ = legacy_cull;
    static const char* trace_cull_env = std::getenv("PT_LIGHT_CULL_TRACE");
    static const bool trace_cull = trace_cull_env != nullptr;
    static const bool trace_cull_every = trace_cull && std::string_view(trace_cull_env) == "every";
    const bool trace_cull_frame = trace_cull && (trace_cull_every || frame_counter_ % 60 == 0);
    static const bool light_changes = std::getenv("PT_LIGHT_CHANGES") != nullptr;
    main_occluders_ = {};
    mirror_occluders_ = {};
    if (!legacy_cull) {
        const lightcull::OccluderLimits& limits = lightcull::LimitsFromEnv();
        main_cull_view_projection_ = unjittered * gl_view;
        main_occluders_ = lightcull::BuildOccluderVolumes(lighting.occluders, main_cull_view_projection_, camera.position, limits);
        if (mirror_active_) {
            mirror_occluders_ = lightcull::BuildOccluderVolumes(lighting.occluders, mirror_current_view_projection_, mirror_view_.eye, limits);
        }
        if (trace_cull_frame) {
            const auto describe = [](const lightcull::OccluderSet& set, size_t source) {
                for (const lightcull::OccluderVolume& v : set.volumes) {
                    if (v.source == source) {
                        return std::format("kept (area {:.3f} distance {:.2f} planes {})", v.area, v.distance, v.plane_count);
                    }
                }
                return std::string(lightcull::VerdictName(set.verdicts[source]));
            };
            for (size_t i = 0; i < lighting.occluders.size(); ++i) {
                const glm::vec3 q = lighting.occluders[i].points[0];
                LogInfo("light cull: occluder {} at ({:.2f} {:.2f} {:.2f}) {}{}", i, q.x, q.y, q.z, describe(main_occluders_, i),
                        mirror_active_ ? " mirror view " + describe(mirror_occluders_, i) : std::string());
            }
        }
    }
    {
        // Models hidden behind the level's occluders (OccluderEx entities: the walls the original engine culled its rendering with, switched
        // on and off by the scripts with the rest of the level) are not drawn in the camera views: Visible() drops them from the G-buffer,
        // decal, forward and velocity passes. The shadow views keep them, as a model out of sight can still cast a shadow into view. A draw's
        // bounding sphere, taken as a box, must lie wholly inside one occluder's volume (the same volumes as the light culling).
        // PT_MODEL_OCCLUSION=0 or the toggle off: every draw in the frustum is drawn, as before.
        static const bool occlusion_off = std::getenv("PT_MODEL_OCCLUSION") != nullptr && std::atoi(std::getenv("PT_MODEL_OCCLUSION")) == 0;
        const bool cull_main = toggles.model_occlusion && !occlusion_off && !main_occluders_.volumes.empty();
        const bool cull_mirror = toggles.model_occlusion && !occlusion_off && mirror_active_ && !mirror_occluders_.volumes.empty();
        uint32_t in_view = 0;
        uint32_t occluded = 0;
        uint32_t occluded_triangles = 0;
        for (Draw& d : draws_) {
            d.occluded_views = 0;
            // by the whole model's sphere: some occluders are wider than their wall, and a piece of its own would sooner fall wholly behind one
            const glm::vec3 lo = d.mesh_center - glm::vec3(d.mesh_radius);
            const glm::vec3 hi = d.mesh_center + glm::vec3(d.mesh_radius);
            if ((d.hidden_views & 1u) == 0 && Visible(d, main_view_.planes)) {
                ++in_view;
                if (cull_main && lightcull::FindOccludingVolume(lo, hi, main_occluders_) >= 0) {
                    d.occluded_views |= 1u;
                    ++occluded;
                    occluded_triangles += d.sub->index_count / 3;
                }
            }
            if (cull_mirror && (d.hidden_views & 2u) == 0 && lightcull::FindOccludingVolume(lo, hi, mirror_occluders_) >= 0) {
                d.occluded_views |= 2u;
            }
        }
        stats_.models_in_view = in_view;
        stats_.models_occluded = occluded;
        stats_.triangles_occluded = occluded_triangles;
    }
    for (const SceneLight& l : lighting.lights) {
        if (static const char* light_only = std::getenv("PT_LIGHT_ONLY"); light_only && l.name.find(light_only) == std::string::npos) {
            continue;
        }
        if (static const char* light_skip = std::getenv("PT_FRAME_LIGHT_SKIP"); light_skip && l.name.find(light_skip) != std::string::npos) {
            continue;
        }
        if (light_count_ >= gpu::kMaxLights) {
            break;
        }
        const LightBox box = LightGridBox(l);
        const bool explain = trace_cull_frame || light_changes;
        std::string drop;
        if (legacy_cull) {
            const bool in_planes = BoxInPlanes((box.lo + box.hi) * 0.5f, (box.hi - box.lo) * 0.5f, main_view_.planes);
            if (!in_planes && !mirror_active_) {
                drop = "box outside the view planes";
            } else if (!mirror_active_) {
                for (size_t oi = 0; oi < lighting.occluders.size(); ++oi) {
                    if (BoxOccluded(box.lo, box.hi, camera.position, lighting.occluders[oi])) {
                        const glm::vec3 q = lighting.occluders[oi].points[0];
                        drop = explain ? std::format("occluder {} at ({:.2f} {:.2f} {:.2f}) hides box ({:.2f} {:.2f} {:.2f})-({:.2f} {:.2f} {:.2f})", oi, q.x,
                                                     q.y, q.z, box.lo.x, box.lo.y, box.lo.z, box.hi.x, box.hi.y, box.hi.z)
                                       : std::string("an occluder hides its box");
                        break;
                    }
                }
            }
        } else {
            const auto view_drop = [&](const ViewSetup& view, const lightcull::OccluderSet& occluders, const char* name) -> std::string {
                if (!BoxInCullView(view, box)) {
                    return std::format("{} outside the {} view", lightcull::GridFromEnv().valid ? "grid box" : "box", name);
                }
                const int hider = lightcull::FindOccludingVolume(box.lo, box.hi, occluders);
                if (hider < 0) {
                    return std::string();
                }
                if (!explain) {
                    return std::string("an occluder hides its box");
                }
                const lightcull::OccluderVolume& v = occluders.volumes[hider];
                const glm::vec3 q = lighting.occluders[v.source].points[0];
                return std::format("{} view occluder {} at ({:.2f} {:.2f} {:.2f}) (area {:.3f} distance {:.2f}) hides box ({:.2f} {:.2f} {:.2f})-({:.2f} {:.2f} "
                                   "{:.2f})",
                                   name, v.source, q.x, q.y, q.z, v.area, v.distance, box.lo.x, box.lo.y, box.lo.z, box.hi.x, box.hi.y, box.hi.z);
            };
            drop = view_drop(main_view_, main_occluders_, "camera");
            if (!drop.empty() && mirror_active_) {
                const std::string mirror_drop = view_drop(mirror_view_, mirror_occluders_, "mirror");
                drop = mirror_drop.empty() ? std::string() : drop + "; " + mirror_drop;
            }
        }
        const glm::vec3 cull_rank = l.has_rank_point ? l.rank_point : (box.lo + box.hi) * 0.5f;
        const glm::vec3 cull_lod = LightLodScales(l, cull_rank, camera.position, camera.Forward(), projection[0][0]);
        const float cull_gate = glm::pi<float>() * (l.intensity.x + l.intensity.y + l.intensity.z) * exposure_;
        if (trace_cull_frame) {
            std::string reason = drop;
            if (reason.empty() && cull_lod.y <= 0.0f) {
                reason = "lod.y is zero";
            } else if (reason.empty() && cull_gate < 0.01f) {
                reason = "intensity times exposure below 0.01";
            }
            LogInfo("light cull: {} {} pos ({:.2f} {:.2f} {:.2f}) rank ({:.2f} {:.2f} {:.2f}) dist {:.2f} lod.y {:.4f} gate {:.4f} shadow {:.3f}{}",
                    reason.empty() ? "kept" : "DROPPED", l.name, l.position.x, l.position.y, l.position.z, cull_rank.x, cull_rank.y, cull_rank.z,
                    glm::distance(camera.position, cull_rank), cull_lod.y, cull_gate, l.shadow_strength * cull_lod.z,
                    reason.empty() ? std::string() : std::format(" ({})", reason));
        }
        if (!drop.empty()) {
            if (light_changes) cull_reasons_[l.name] = drop;
            continue;
        }
        const glm::vec3& rank = cull_rank;
        const glm::vec3& lod = cull_lod;
        if (static const bool log_light_lod = std::getenv("PT_LIGHT_LOD") != nullptr; log_light_lod && frame_counter_ % 120 == 0) {
            LogInfo("light lod: {} scales ({:.4f} {:.4f} {:.4f}) shadow {:.4f} rank ({:.3f} {:.3f} {:.3f})",
                    l.name, lod.x, lod.y, lod.z, l.shadow_strength * lod.z, rank.x, rank.y, rank.z);
        }
        if (lod.y <= 0.0f) {
            if (light_changes) cull_reasons_[l.name] = "lod.y is zero";
            continue;
        }
        if (glm::pi<float>() * (l.intensity.x + l.intensity.y + l.intensity.z) * exposure_ < 0.01f) {
            if (light_changes) cull_reasons_[l.name] = "intensity times exposure below 0.01";
            continue;
        }
        gpu::Light& g = frame_->lights[light_count_++];
        g = gpu::Light{};
        const bool spot = l.type == LightType::Spot;
        g.position = glm::vec4(l.position, spot ? 1.0f : 0.0f);
        g.color = glm::vec4(l.intensity, l.source_radius);
        g.direction = glm::vec4(glm::normalize(l.direction), l.shadow_bias);
        const float outer = l.outer_range + l.dimmer;
        g.range = glm::vec4(l.dimmer, l.inner_range, 1.0f / std::max(outer * outer * outer * outer, 1.0e-12f),
                            ShadowLegacy() ? 0.0f : l.view_bias);
        g.cone = spot ? glm::vec4(l.cos_outer, l.inv_cone_range, l.cone_exponent, l.dimmer) : glm::vec4(0.0f, 0.0f, 0.0f, -1.0f);
        g.shadow_cone = glm::vec4(l.shadow_cos_outer, l.shadow_inv_cone_range, 0.0f, 0.0f);
        g.scales = glm::vec4(l.specular_scale * lod.x, l.diffuse_scale * lod.y, l.shadow_strength * lod.z, l.cast_shadow ? 1.0f : 0.0f);
        const bool own_mask = l.masked && l.mask_texture >= 0;
        g.info = glm::ivec4(-1, l.masked && !own_mask ? static_cast<int>(gpu::kResMask) : -1, l.has_area ? 1 : 0, own_mask ? l.mask_texture + 1 : 0);
        g.area = l.has_area ? l.area_to_box : glm::mat4(0.0f);
        if (l.masked) {
            const glm::vec3 dir = glm::normalize(l.direction);
            const glm::vec3 up = std::abs(glm::dot(dir, glm::normalize(l.up))) < 0.95f ? glm::normalize(l.up) : AnyPerpendicular(dir);
            glm::mat4 flip(1.0f);
            flip[1][1] = -1.0f;
            g.mask = flip * ReverseZPerspective(std::max(l.mask_fov, 0.01f), 1.0f, 0.005f) * glm::lookAt(l.position, l.position + dir, up);
        }
        light_sources_.push_back(&l);
        light_boxes_.push_back(box);
    }

    probe_order_.clear();
    for (uint32_t i = 0; i < lighting.probes.size() && probe_order_.size() < gpu::kMaxProbes; ++i) {
        probe_order_.push_back(i);
    }
    std::stable_sort(probe_order_.begin(), probe_order_.end(),
                     [&](uint32_t a, uint32_t b) { return lighting.probes[a].priority > lighting.probes[b].priority; });
    for (uint32_t index : probe_order_) {
        const SceneProbe& p = lighting.probes[index];
        gpu::Probe& g = frame_->probes[probe_count_++];
        g.box = p.world_to_box;
        g.positive = glm::vec4(p.positive_scale, p.weight);
        g.negative = glm::vec4(p.negative_scale, 0.0f);
        for (int i = 0; i < 9; ++i) {
            g.sh[i] = glm::vec4(p.sh[i], 0.0f);
        }
    }
    if (static const char* probe_at = std::getenv("PT_PROBE_AT"); probe_at) {
        glm::vec3 at(0.0f);
        glm::vec3 n(0.0f, 1.0f, 0.0f);
        std::sscanf(probe_at, "%f %f %f %f %f %f", &at.x, &at.y, &at.z, &n.x, &n.y, &n.z);
        n = glm::normalize(n);
        const glm::vec3 pn(-n.x, -n.z, n.y);
        glm::vec3 blend(0.0f);
        for (uint32_t i = 0; i < probe_count_; ++i) {
            const SceneProbe& p = lighting.probes[probe_order_[i]];
            const glm::vec3 q = glm::vec3(p.world_to_box * glm::vec4(at, 1.0f));
            const glm::vec3 f = glm::min(glm::clamp((1.0f - q) * p.positive_scale, 0.0f, 1.0f), glm::clamp((1.0f + q) * p.negative_scale, 0.0f, 1.0f));
            const float w = p.weight * f.x * f.y * f.z;
            if (w <= 0.0f) {
                continue;
            }
            const glm::vec3 e = p.sh[0] + p.sh[1] * pn.y + p.sh[2] * pn.z + p.sh[3] * pn.x + p.sh[4] * (pn.x * pn.y) + p.sh[5] * (pn.y * pn.z) +
                                p.sh[6] * (3.0f * pn.z * pn.z - 1.0f) + p.sh[7] * (pn.x * pn.z) + p.sh[8] * (pn.x * pn.x - pn.y * pn.y);
            blend = glm::max(glm::vec3(0.0f), w * e) + blend * std::max(0.0f, 1.0f - w);
            const glm::vec3 c(p.box_world[3]);
            LogInfo("probe at: #{} {} priority {} box centre ({:.2f} {:.2f} {:.2f}) q ({:.2f} {:.2f} {:.2f}) weight {:.3f} irradiance ({:.4f} {:.4f} {:.4f})",
                    i, p.name, p.priority, c.x, c.y, c.z, q.x, q.y, q.z, w, e.x, e.y, e.z);
        }
        LogInfo("probe at: blend ({:.4f} {:.4f} {:.4f})", blend.x, blend.y, blend.z);
    }
    BuildShadowViews(lighting, camera.position);
    if (static const bool light_changes = std::getenv("PT_LIGHT_CHANGES") != nullptr; light_changes) {
        std::map<std::string, std::pair<bool, float>> now;
        for (uint32_t i = 0; i < light_count_; ++i) {
            now[light_sources_[i]->name] = {(light_shadow_views_[i] & 1) != 0, frame_->lights[i].scales.y};
        }
        for (const auto& [name, state] : now) {
            auto before = light_change_state_.find(name);
            if (before == light_change_state_.end()) {
                LogInfo("light change: frame {} eye ({:.2f} {:.2f} {:.2f}) {} ENTERS shadow {} diffuse {:.3f}", frame_counter_, camera.position.x,
                        camera.position.y, camera.position.z, name, state.first, state.second);
            } else if (before->second.first != state.first) {
                const auto why = shadow_reasons_.find(name);
                LogInfo("light change: frame {} eye ({:.2f} {:.2f} {:.2f}) {} shadow {} -> {} diffuse {:.3f}{}", frame_counter_, camera.position.x,
                        camera.position.y, camera.position.z, name, before->second.first, state.first, state.second,
                        why != shadow_reasons_.end() ? ": " + why->second : std::string());
            } else if (std::abs(before->second.second - state.second) > 0.25f) {
                LogInfo("light change: frame {} eye ({:.2f} {:.2f} {:.2f}) {} diffuse {:.3f} -> {:.3f}", frame_counter_, camera.position.x,
                        camera.position.y, camera.position.z, name, before->second.second, state.second);
            }
        }
        for (const auto& [name, state] : light_change_state_) {
            if (!now.contains(name)) {
                const auto reason = cull_reasons_.find(name);
                LogInfo("light change: frame {} eye ({:.2f} {:.2f} {:.2f}) {} LEAVES (shadow {} diffuse {:.3f}): {}", frame_counter_, camera.position.x,
                        camera.position.y, camera.position.z, name, state.first, state.second,
                        reason != cull_reasons_.end() ? reason->second : std::string("not in the scene's lights"));
            }
        }
        light_change_state_ = std::move(now);
        cull_reasons_.clear();
    }
    stats_.draws = static_cast<uint32_t>(draws_.size());
    stats_.lights = light_count_;
    stats_.probes = probe_count_;
    stats_.shadow_views = static_cast<uint32_t>(shadow_views_.size());
}

bool SceneRenderer::BoxInCullView(const ViewSetup& view, const LightBox& box) const {
    if (const lightcull::LightGrid& grid = lightcull::GridFromEnv(); grid.valid) {
        return lightcull::GridBoxInFrustum(box.lo, box.hi, view.view_bit == 1 ? main_cull_view_projection_ : mirror_current_view_projection_, grid);
    }
    return BoxInPlanes((box.lo + box.hi) * 0.5f, (box.hi - box.lo) * 0.5f, view.planes);
}

bool SceneRenderer::PartialShadows() const {
    static const bool off = std::getenv("PT_SHADOW_PARTIAL") != nullptr && std::atoi(std::getenv("PT_SHADOW_PARTIAL")) == 0;
    return toggles.shadow_partial && !off;
}

// Atlas tiles (x + y * kShadowTiles) for this frame's shadowed lights, the most important first. Each light keeps the tiles it had as long as no
// other light needed them: after the camera turned away and back its depth is still in place, where tiles handed out in order of importance move
// with every change of the ranking and are all drawn again. New lights take the tiles unused the longest. Empty when the lights do not all fit
// this way (point lights need two tiles side by side, and spots can sit in halves of pairs): the caller then packs them in order.
std::vector<uint32_t> SceneRenderer::PlaceShadowTiles(const std::vector<TileWish>& wishes) {
    constexpr uint32_t kNone = ~0u;
    std::vector<uint32_t> placed(wishes.size(), kNone);
    bool taken[kShadowTiles][kShadowTiles] = {};
    const auto take = [&](size_t i, uint32_t x, uint32_t y) {
        placed[i] = x + y * kShadowTiles;
        for (uint32_t k = 0; k < wishes[i].width; ++k) {
            taken[y][x + k] = true;
        }
    };
    for (size_t i = 0; i < wishes.size(); ++i) {
        const TileWish& wish = wishes[i];
        for (uint32_t cell = 0; wish.light != 0 && placed[i] == kNone && cell < kShadowTiles * kShadowTiles; cell += wish.width) {
            const uint32_t x = cell % kShadowTiles;
            const uint32_t y = cell / kShadowTiles;
            const TileOwner& owner = shadow_owners_[y][x];
            if (owner.light == wish.light && owner.width == wish.width && owner.part == 0 && !taken[y][x]) {
                take(i, x, y);
            }
        }
    }
    for (size_t i = 0; i < wishes.size(); ++i) {
        if (placed[i] != kNone) {
            continue;
        }
        const uint32_t width = wishes[i].width;
        uint32_t best = kNone;
        uint32_t best_last = 0;
        for (uint32_t cell = 0; cell < kShadowTiles * kShadowTiles; cell += width) {
            const uint32_t x = cell % kShadowTiles;
            const uint32_t y = cell / kShadowTiles;
            const uint32_t mate = x ^ 1u;
            if (taken[y][x] || (width == 2 && taken[y][mate])) {
                continue;
            }
            // a spot in one half of a pair makes the whole pair useless to its point light, so a pair is as old as its younger half; of two equally
            // old places, a spot takes the half of a pair that is split already
            uint32_t last = shadow_owners_[y][x].last;
            if (width == 2 || shadow_owners_[y][x].width == 2) {
                last = std::max(last, shadow_owners_[y][mate].last);
            }
            if (width == 1 && taken[y][mate] && last > 0) {
                --last;
            }
            if (best == kNone || last < best_last) {
                best = cell;
                best_last = last;
            }
        }
        if (best == kNone) {
            for (auto& row : shadow_owners_) {
                std::fill(std::begin(row), std::end(row), TileOwner{});
            }
            return {};
        }
        take(i, best % kShadowTiles, best / kShadowTiles);
    }
    for (size_t i = 0; i < wishes.size(); ++i) {
        const uint32_t x = placed[i] % kShadowTiles;
        const uint32_t y = placed[i] / kShadowTiles;
        for (uint32_t k = 0; k < wishes[i].width; ++k) {
            TileOwner& owner = shadow_owners_[y][x + k];
            if (owner.light != wishes[i].light && owner.width == 2) {
                shadow_owners_[y][(x + k) ^ 1u].light = 0;  // the pair is broken up
            }
            owner = {wishes[i].light, frame_counter_ + 1, static_cast<uint8_t>(wishes[i].width), static_cast<uint8_t>(k)};
        }
    }
    return placed;
}

void SceneRenderer::BuildShadowViews(const SceneLighting& lighting, const glm::vec3& eye) {
    shadow_views_.clear();
    shadow_reasons_.clear();
    light_upload_count_ = light_count_;
    light_shadow_views_.assign(light_count_, 0);
    mirror_shadow_lights_.assign(light_count_, gpu::kInvalid);
    if (!toggles.shadows) {
        return;
    }
    struct Candidate {
        uint32_t light = 0;
        float score = 0.0f;
        uint8_t priority = 0;
        uint8_t view_bit = 1;
    };
    light_shadow_views_.assign(light_count_, 0);
    mirror_shadow_lights_.assign(light_count_, gpu::kInvalid);
    light_upload_count_ = light_count_;
    std::vector<Candidate> ranked;
    const auto occluded = [&](const ViewSetup& view, const LightBox& box) {
        if (legacy_light_cull_) {
            return std::any_of(lighting_->occluders.begin(), lighting_->occluders.end(),
                               [&](const SceneOccluder& o) { return BoxOccluded(box.lo, box.hi, view.eye, o); });
        }
        return lightcull::FindOccludingVolume(box.lo, box.hi, view.view_bit == 1 ? main_occluders_ : mirror_occluders_) >= 0;
    };
    auto select = [&](const ViewSetup& view, uint32_t normal_limit, uint32_t total_limit) {
        std::vector<Candidate> order;
        for (uint32_t i = 0; i < light_count_; ++i) {
            const SceneLight& src = *light_sources_[i];
            const LightBox& box = light_boxes_[i];
            const char* why = !src.cast_shadow                                ? "no castShadow"
                              : frame_->lights[i].scales.z <= 0.0f             ? "shadow LOD scale 0"
                              : (src.hidden_views & view.view_bit) != 0        ? "hidden in the view"
                              : !(legacy_light_cull_ ? BoxInPlanes((box.lo + box.hi) * 0.5f, (box.hi - box.lo) * 0.5f, view.planes) : BoxInCullView(view, box))
                                  ? "box outside the view planes"
                              : occluded(view, box) ? "an occluder hides its box"
                                                    : nullptr;
            if (why) {
                if (view.view_bit == 1) shadow_reasons_[src.name] = why;
                continue;
            }
            const glm::vec3 d = (src.has_rank_point ? src.rank_point : (box.lo + box.hi) * 0.5f) - view.eye;
            const float factor = src.type == LightType::Spot ? 0.63661977f : 1.0f;
            float score = (src.intensity.x + src.intensity.y + src.intensity.z) * factor / std::max(glm::dot(d, d), 1.0e-12f);
            if (legacy_light_cull_ && view.view_bit == 1 && previous_shadowed_.contains(src.name)) {
                score *= 1.25f;
            }
            order.push_back({i, score, src.priority, view.view_bit});
        }
        std::stable_sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
        std::stable_sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) { return a.priority < b.priority; });
        if (view.view_bit == 1) ranked = order;
        std::vector<Candidate> selected;
        uint32_t normal = 0;
        for (const Candidate& c : order) {
            if (selected.size() >= total_limit) {
                if (view.view_bit == 1) shadow_reasons_[light_sources_[c.light]->name] = "over the total limit";
                continue;
            }
            if (c.priority < 0x80) {
                if (normal >= normal_limit) {
                    if (view.view_bit == 1) shadow_reasons_[light_sources_[c.light]->name] = std::format("over the normal limit (score {:.4f})", c.score);
                    continue;
                }
                ++normal;
            }
            selected.push_back(c);
        }
        return selected;
    };
    const uint32_t normal_limit = lighting.screen.wide_shadow_limit ? 10u : 3u;
    std::vector<Candidate> candidates = legacy_light_cull_ ? select(main_view_, 4, 12) : select(main_view_, normal_limit, normal_limit + 5);
    if (normal_limit != shown_shadow_limit_) {
        shown_shadow_limit_ = normal_limit;
        LogInfo("shadow selection: main view limits {} and {} ({} of {} candidates shadowed)", normal_limit, normal_limit + 5,
                candidates.size(), ranked.size());
    }
    previous_shadowed_.clear();
    for (const Candidate& c : candidates) {
        light_shadow_views_[c.light] |= 1;
        previous_shadowed_.insert(light_sources_[c.light]->name);
    }
    // The mirror's lights had shadow maps of their own, drawn from scratch, because the two views do not show the same casters (the player's body
    // is only in the mirror). Most of it is the same picture twice: a light that is shadowed in the main view too, and that no such caster
    // reaches, now uses the main view's map in the mirror as well; one that only casters of the mirror reach gets a copy of the main view's
    // map with those drawn on top (ShadowView::base). A caster only the main view shows cannot be taken out of a copy: a map of its own again.
    // The mirror itself does not count: its shadow falls on what is behind it, which its reflection never shows.
    static const bool own_maps = std::getenv("PT_MIRROR_SHADOWS") != nullptr && std::atoi(std::getenv("PT_MIRROR_SHADOWS")) == 0;
    const bool share_maps = toggles.mirror_shadows && !own_maps && !rt_active_;
    const auto one_view_casters = [&](uint32_t light) {  // bit 0: a caster hidden from the main view reaches the light, bit 1: from the mirror
        const SceneLight& l = *light_sources_[light];
        uint32_t found = 0;
        for (const Draw& d : draws_) {
            const uint32_t hidden = d.hidden_views & 3u;
            if (d.sub->shadow && !d.mirror_glass && (hidden == 1u || hidden == 2u) && glm::length(d.mesh_center - l.position) <= l.outer_range + d.mesh_radius) {
                found |= hidden;
            }
        }
        return found;
    };
    std::vector<std::pair<uint32_t, uint32_t>> copies;  // the mirror's copy of a light, and the light
    if (mirror_active_) {
        const auto mirror_candidates = select(mirror_view_, 2, 4);
        for (Candidate c : mirror_candidates) {
            const uint32_t original = c.light;
            if (share_maps && (light_shadow_views_[original] & 1u) != 0) {
                const uint32_t only = one_view_casters(original);
                if (only == 0) {
                    mirror_shadow_lights_[original] = original;
                    continue;
                }
                if (only == 1u) {
                    copies.emplace_back(light_upload_count_, original);
                }
            }
            if (light_upload_count_ >= gpu::kMaxLights) break;
            const uint32_t copy = light_upload_count_++;
            frame_->lights[copy] = frame_->lights[original];
            mirror_shadow_lights_[original] = copy;
            light_sources_.push_back(light_sources_[original]);
            light_boxes_.push_back(light_boxes_[original]);
            c.light = copy;
            candidates.push_back(c);
        }
    }
    if (static const bool trace_selection = std::getenv("PT_SHADOW_SELECTION") != nullptr; trace_selection) {
        static uint32_t trace_frame = 0;
        if (++trace_frame % 120 == 0) {
            LogInfo("shadow selection: eye ({:.3f} {:.3f} {:.3f}) RT {}", eye.x, eye.y, eye.z, rt_active_);
            for (const Candidate& c : ranked) {
                const bool selected = std::any_of(candidates.begin(), candidates.end(), [&](const Candidate& s) { return s.light == c.light; });
                LogInfo("shadow selection: {} priority {} score {:.5f} strength {:.3f} selected {}", light_sources_[c.light]->name,
                        c.priority, c.score, frame_->lights[c.light].scales.z, selected);
            }
        }
    }
    if (rt_active_) {
        const uint32_t samples = raytracing.soft_shadows ? (2u << std::clamp(graphics.ray_quality,0,2)) : 1u;
        for (const Candidate& c : candidates) {
            const uint32_t casters = c.view_bit;
            frame_->lights[c.light].info.x = static_cast<int>(casters | (rt_cull_ << 8) | (samples << 16));
        }
        return;
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    const uint32_t shadow_tile = shadow_.Extent().width / kShadowTiles;
    const uint32_t shadow_size = shadow_.Extent().width;
    bool used[kShadowTiles][kShadowTiles] = {};
    auto allocate = [&](uint32_t width, uint32_t height, uint32_t& tx, uint32_t& ty) {
        for (uint32_t y = 0; y + height <= kShadowTiles; y += height) {
            for (uint32_t x = 0; x + width <= kShadowTiles; x += width) {
                bool free = true;
                for (uint32_t j = 0; j < height; ++j) {
                    for (uint32_t k = 0; k < width; ++k) {
                        free = free && !used[y + j][x + k];
                    }
                }
                if (free) {
                    for (uint32_t j = 0; j < height; ++j) {
                        for (uint32_t k = 0; k < width; ++k) {
                            used[y + j][x + k] = true;
                        }
                    }
                    tx = x;
                    ty = y;
                    return true;
                }
            }
        }
        return false;
    };
    std::vector<uint32_t> placed;
    if (PartialShadows()) {
        std::vector<TileWish> wishes;
        wishes.reserve(candidates.size());
        for (const Candidate& c : candidates) {
            const SceneLight& src = *light_sources_[c.light];
            TileWish wish;
            wish.width = frame_->lights[c.light].position.w > 0.5f ? 1u : 2u;
            if (!src.name.empty() || src.id != 0) {
                wish.light = 1469598103934665603ull ^ src.id;
                for (const char letter : src.name) {
                    wish.light = (wish.light ^ static_cast<uint8_t>(letter)) * 1099511628211ull;
                }
                wish.light = ((wish.light ^ c.view_bit) * 1099511628211ull) | 1ull;
            }
            wishes.push_back(wish);
        }
        placed = PlaceShadowTiles(wishes);
    }
    for (size_t n = 0; n < candidates.size(); ++n) {
        const Candidate& c = candidates[n];
        if (view_count_ + 2 > gpu::kMaxViews) {
            break;
        }
        gpu::Light& g = frame_->lights[c.light];
        const SceneLight* src = light_sources_[c.light];
        const bool spot = g.position.w > 0.5f;
        uint32_t tx = 0;
        uint32_t ty = 0;
        if (!placed.empty()) {
            tx = placed[n] % kShadowTiles;
            ty = placed[n] / kShadowTiles;
        } else if (!allocate(spot ? 1u : 2u, 1u, tx, ty)) {
            continue;
        }
        const float tile_uv = static_cast<float>(shadow_tile) / static_cast<float>(shadow_size);
        const glm::vec3 pos = glm::vec3(g.position);
        if (spot) {
            const glm::vec3 dir = glm::normalize(glm::vec3(g.direction));
            const glm::vec3 up = std::abs(glm::dot(dir, glm::normalize(src->up))) < 0.95f ? glm::normalize(src->up) : AnyPerpendicular(dir);
            const float half = std::atan(std::abs(std::tan(src->shadow_fov * 0.5f)));
            const float fov = std::clamp(2.0f * half, glm::radians(1.0f), glm::radians(179.0f));
            const float near_plane = std::max(src->inner_range, 1.0e-3f);
            const float far_plane = std::max(src->outer_range, 2.0f * near_plane);
            const glm::mat4 proj = SpotShadowProjection(fov, near_plane, far_plane);
            const glm::mat4 look = glm::lookAt(pos, pos + dir, up);
            gpu::View& v = frame_->views[view_count_];
            v = gpu::View{};
            v.view_projection = proj * look;
            v.view = look;
            v.projection_param = glm::vec4(1.0f, 1.0f, near_plane, 1.0f);
            v.eye = glm::vec4(pos, 0.0f);
            ShadowView sv;
            sv.view = view_count_++;
            sv.light = c.light;
            sv.casters = c.view_bit;
            sv.rect = {{static_cast<int32_t>(tx * shadow_tile), static_cast<int32_t>(ty * shadow_tile)}, {shadow_tile, shadow_tile}};
            sv.center = pos;
            sv.radius = src->outer_range;
            ExtractPlanes(v.view_projection, sv.planes);
            sv.frustum = true;
            sv.bias_constant = ShadowLegacy() ? -1.5f : 0.0f;
            sv.bias_slope = ShadowLegacy() ? -2.0f : 0.0f;
            sv.cull = VK_CULL_MODE_FRONT_BIT;
            shadow_views_.push_back(sv);
            const float half_texel = ShadowLegacy() ? 0.0f : 1.0f / static_cast<float>(shadow_tile);
            g.shadow = glm::translate(glm::mat4(1.0f), glm::vec3(half_texel, half_texel, 0.0f)) * v.view_projection;
            g.shadow_rect = glm::vec4(tx * tile_uv, ty * tile_uv, tile_uv, tile_uv);
        } else {
            const float n = static_cast<float>(shadow_tile);
            const float r = src->outer_range;
            const float k = r * n / (n - 2.0f);
            const glm::mat4 rotation = glm::lookAt(pos, pos + glm::vec3(0.0f, -1.0f, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f));
            const glm::mat4 light_space = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 1.0f, -1.0f)) * rotation;
            for (int side = 0; side < 2; ++side) {
                gpu::View& v = frame_->views[view_count_];
                v = gpu::View{};
                v.view = light_space;
                v.projection_param = glm::vec4(1.0f, 1.0f, 0.05f, 2.0f);
                v.eye = glm::vec4(pos, side == 0 ? -1.0f : 1.0f);
                v.shadow = glm::vec4(1.0f / k, 0.0f, 0.0f, 0.0f);
                ShadowView sv;
                sv.view = view_count_++;
                sv.light = c.light;
                sv.casters = c.view_bit;
                sv.rect = {{static_cast<int32_t>((tx + side) * shadow_tile), static_cast<int32_t>(ty * shadow_tile)}, {shadow_tile, shadow_tile}};
                sv.center = pos;
                sv.radius = r;
                sv.frustum = false;
                sv.bias_constant = ShadowLegacy() ? -1.5f : 0.0f;
                sv.bias_slope = ShadowLegacy() ? -2.0f : 0.0f;
                sv.cull = side == 0 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
                shadow_views_.push_back(sv);
            }
            g.shadow = light_space;
            g.cone = glm::vec4(r - k, 1.0f / std::max(r, 1.0e-4f), 1.0f / std::max(k, 1.0e-4f), -1.0f);
            g.shadow_rect = glm::vec4(tx * tile_uv, ty * tile_uv, 2.0f * tile_uv, tile_uv);
        }
        g.info.x = static_cast<int>(tx + ty * kShadowTiles);
    }
    for (ShadowView& sv : shadow_views_) {
        const auto copy = std::find_if(copies.begin(), copies.end(), [&](const auto& pair) { return pair.first == sv.light; });
        for (size_t k = 0; copy != copies.end() && k < shadow_views_.size(); ++k) {
            if (shadow_views_[k].light == copy->second && shadow_views_[k].cull == sv.cull) {  // the two halves of a point light differ in cull
                sv.base = static_cast<int>(k);
                break;
            }
        }
    }
    // With the views at hand it can be told exactly: a copy that no caster of its own reaches in any of its views is the main view's map, used as it is.
    bool dropped = false;
    std::vector<bool> drop(shadow_views_.size(), false);
    for (const auto& [copy, original] : copies) {
        bool needed = false;
        bool made = false;
        for (const ShadowView& sv : shadow_views_) {
            if (sv.light != copy) {
                continue;
            }
            made = true;
            needed = needed || sv.base < 0 || std::any_of(draws_.begin(), draws_.end(), [&](const Draw& d) {
                VkRect2D area;
                return d.sub->shadow && (d.hidden_views & 3u) == 1u && glm::length(d.mesh_center - sv.center) <= sv.radius + d.mesh_radius &&
                       !(sv.frustum && !SphereInPlanes(d.mesh_center, d.mesh_radius, sv.planes)) && CasterArea(sv, frame_->views[sv.view], d, area);
            });
        }
        if (!made || needed) {
            continue;
        }
        mirror_shadow_lights_[original] = original;
        for (size_t k = 0; k < shadow_views_.size(); ++k) {
            drop[k] = drop[k] || shadow_views_[k].light == copy;
        }
        dropped = true;
    }
    if (dropped) {
        std::vector<ShadowView> kept;
        std::vector<int> place(shadow_views_.size(), -1);
        for (size_t k = 0; k < shadow_views_.size(); ++k) {
            if (!drop[k]) {
                place[k] = static_cast<int>(kept.size());
                kept.push_back(shadow_views_[k]);
            }
        }
        for (ShadowView& sv : kept) {
            sv.base = sv.base >= 0 ? place[static_cast<size_t>(sv.base)] : -1;
        }
        shadow_views_ = std::move(kept);
    }
}

void SceneRenderer::SetTppFog(const TppAtmosphereSettings& tpp) {
    const float log_exposure = std::log2(std::max(exposure_, 1.0e-12f));
    float offset = tpp.exposure_offset_values[0];
    if (log_exposure <= tpp.exposure_offset_targets[0]) {
        offset = tpp.exposure_offset_values[2];
        for (int i = 0; i < 2; ++i) {
            const float a = tpp.exposure_offset_targets[i];
            const float b = tpp.exposure_offset_targets[i + 1];
            if (log_exposure <= a && log_exposure > b) {
                const float k = (log_exposure - a) / (b - a);
                offset = tpp.exposure_offset_values[i] + (tpp.exposure_offset_values[i + 1] - tpp.exposure_offset_values[i]) * k;
            }
        }
    }
    const float e = exposure_ * std::exp2(offset);
    frame_->fog[0] = glm::vec4(tpp.fog_density, tpp.fog_falloff, tpp.fog_near, std::max(tpp.fog_far, 10.0f));
    frame_->fog[1] = glm::vec4(tpp.fog_self * e, 1.0f);
    frame_->fog[2] = glm::vec4(tpp.fog_mie, tpp.fog_mie_anisotropy);
    frame_->fog[3] = glm::vec4(tpp.fog_rayleigh, e * tpp.dir_gain * glm::length(tpp.dir_color));
    frame_->fog[4] = glm::vec4(0.0f);
    frame_->fog[5] = glm::vec4(0.0f);
    frame_->fog[6] = glm::vec4(0.0f);
    frame_->fog[7] = glm::vec4(tpp.light_dir, 0.0f);
}

void SceneRenderer::UploadFrame(FrameSlot& slot) {
    uint8_t* base = static_cast<uint8_t*>(slot.frame_data.mapped);
    std::memcpy(base + offsetof(gpu::FrameData, fog), frame_->fog, sizeof(frame_->fog));
    std::memcpy(base + offsetof(gpu::FrameData, mirror), &frame_->mirror, sizeof(frame_->mirror));
    std::memcpy(base + offsetof(gpu::FrameData, views), frame_->views, sizeof(gpu::View) * view_count_);
    std::memcpy(base + offsetof(gpu::FrameData, lights), frame_->lights, sizeof(gpu::Light) * light_upload_count_);
    std::memcpy(base + offsetof(gpu::FrameData, probes), frame_->probes, sizeof(gpu::Probe) * probe_count_);
    vmaFlushAllocation(renderer_->Context().allocator, slot.frame_data.allocation, 0, VK_WHOLE_SIZE);
    uint8_t* eval = static_cast<uint8_t*>(slot.light_eval.mapped);
    for (uint32_t i = 0; i < light_upload_count_; ++i) {
        std::memcpy(eval + i * gpu::kLightEvalBytes, &frame_->lights[i], gpu::kLightEvalBytes);
    }
    vmaFlushAllocation(renderer_->Context().allocator, slot.light_eval.allocation, 0, VK_WHOLE_SIZE);
    if (!skin_matrices_.empty()) {
        std::memcpy(slot.skin.mapped, skin_matrices_.data(), sizeof(glm::mat4) * skin_matrices_.size());
        vmaFlushAllocation(renderer_->Context().allocator, slot.skin.allocation, 0, sizeof(glm::mat4) * skin_matrices_.size());
    }
}

void SceneRenderer::BindSets(VkCommandBuffer cmd, VkPipelineBindPoint point) {
    const FrameSlot& slot = slots_[renderer_->FrameIndex()];
    VkDescriptorSet sets[2] = {textures_->Set(), post_bindings_ ? slot.post_set : slot.set};
    vkCmdBindDescriptorSets(cmd, point, layout_, 0, 2, sets, 0, nullptr);
}

void SceneRenderer::DrawMesh(VkCommandBuffer cmd, const Draw& draw, uint32_t view, uint32_t flags, bool mirrored, bool no_cull,
                             const glm::vec4* aux, VkCullModeFlags cull, bool shadow_pass) {
    const SubMesh& sub = *draw.sub;
    const bool double_sided = shadow_pass ? sub.shadow_double_sided : sub.double_sided;
    vkCmdSetCullMode(cmd, double_sided || no_cull ? VK_CULL_MODE_NONE : cull);
    vkCmdSetFrontFace(cmd, mirrored ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &draw.mesh->vertices.buffer, &offset);
    vkCmdBindIndexBuffer(cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
    gpu::DrawPush push;
    push.model = draw.transform;
    push.ids = glm::uvec4(view, draw.material, flags, sub.skinned ? draw.skin_base : gpu::kInvalid);
    push.tint = draw.tint;
    if (aux) {
        push.aux[0] = aux[0];
        push.aux[1] = aux[1];
    }
    PushConstants(cmd, &push, sizeof(push));
    vkCmdDrawIndexed(cmd, sub.index_count, 1, sub.first_index, sub.vertex_offset, 0);
}

void SceneRenderer::PushConstants(VkCommandBuffer cmd, const void* data, uint32_t size) {
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, size, data);
}

void SceneRenderer::Fullscreen(VkCommandBuffer cmd, VkPipeline pipeline, const gpu::PassPush& push) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    PushConstants(cmd, &push, sizeof(push));
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

void SceneRenderer::RecordRayTracing(VkCommandBuffer cmd) {
    if (rt_built_frame_ == frame_counter_) {
        return;
    }
    rt_built_frame_ = frame_counter_;
    static const bool skinned = [] {
        const char* env = std::getenv("PT_RT_SKINNED");
        return !env || std::atoi(env) != 0;
    }();
    rt_casters_.clear();
    for (const Draw& d : draws_) {
        if (!skinned && d.sub->skinned && d.skin_base != gpu::kInvalid) {
            continue;
        }
        uint32_t mask = 0;
        if (d.sub->shadow) {
            mask |= ((d.hidden_views & 1u) == 0 ? 1u : 0u) | ((d.hidden_views & 2u) == 0 ? 2u : 0u);
        }
        if (static const char* exclude = std::getenv("PT_SHADOW_EXCLUDE"); exclude && d.mesh->name.find(exclude) != std::string::npos) {
            mask &= ~3u;
        }
        if (static const bool skin_shadow_only = std::getenv("PT_SHADOW_SKIN_ONLY") != nullptr; skin_shadow_only && !d.sub->skinned) {
            mask &= ~3u;
        }
        if (static const bool no_skin_shadow = std::getenv("PT_SHADOW_NO_SKIN") != nullptr; no_skin_shadow && d.sub->skinned) {
            mask &= ~3u;
        }
        const bool deferred = d.sub->pass == RenderPass::Opaque && d.sub->kind == gpu::kKindDeferred;
        const bool forward = (d.sub->pass == RenderPass::Unlit || d.sub->pass == RenderPass::Transparent) && d.sub->kind != gpu::kKindShadowOnly;
        const bool surface = (deferred || forward) && (d.hidden_views & 1u) == 0;
        if (rt_reflections_ && surface) {
            mask |= 4u;
        }
        if (deferred && (d.hidden_views & 1u) == 0) {
            if (rt_ao_active_) {
                mask |= 8u;
            }
            if (rt_contact_active_) {
                bool fitting = false;
                if (d.mesh_radius < 0.5f) {
                    for (const SceneLight* l : light_sources_) {
                        if (glm::distance(l->position, d.mesh_center) < d.mesh_radius + 0.02f) {
                            fitting = true;
                            break;
                        }
                    }
                }
                if (!fitting) {
                    mask |= 16u;
                }
            }
        }
        if (mask == 0) {
            continue;
        }
        RtCaster c;
        c.mesh = d.mesh;
        c.submesh = static_cast<uint32_t>(d.sub - d.mesh->submeshes.data());
        c.transform = d.transform;
        c.material = d.material;
        c.skin_base = d.sub->skinned ? d.skin_base : gpu::kInvalid;
        c.mask = static_cast<uint8_t>(mask);
        c.alpha_test = (textures_->MaterialFlags(d.material) & gpu::kMatAlphaTest) != 0;
        c.double_sided = d.sub->shadow ? d.sub->shadow_double_sided : d.sub->double_sided;
        rt_casters_.push_back(c);
    }
    BindSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE);
    rt_->Build(cmd, renderer_->FrameIndex(), rt_casters_);
    static const bool log_frames = std::getenv("PT_RT_LOG") != nullptr;
    if (log_frames) {
        const RtStats& s = rt_->Stats();
        std::string skinned_meshes;
        for (const RtCaster& c : rt_casters_) {
            if (c.skin_base != gpu::kInvalid) {
                skinned_meshes += std::format(" {}#{}(mask {})", c.mesh->name, c.submesh, c.mask);
            }
        }
        LogInfo("ray tracing: frame {}: {} instances, {} skinned ({} vertices), {} structures built, {} static BLAS so far;{}", frame_counter_,
                s.instances, s.skinned_instances, s.skinned_vertices, s.built_this_frame, s.static_blas, skinned_meshes);
    }
}

// The box around a draw's vertices as this frame's pose puts them (GpuMesh::bone_boxes), in world space. False when it cannot be told.
bool SceneRenderer::PosedBox(const GpuMesh& mesh, const DrawItem& item, bool posed, glm::vec3& lo, glm::vec3& hi) {
    GpuMesh::Box out;
    const auto add = [&out](const glm::mat4& m, const GpuMesh::Box& box) {
        const glm::vec3 middle = glm::vec3(m * glm::vec4((box.lo + box.hi) * 0.5f, 1.0f));
        const glm::vec3 half = (box.hi - box.lo) * 0.5f;
        const glm::vec3 reach = glm::abs(glm::vec3(m[0])) * half.x + glm::abs(glm::vec3(m[1])) * half.y + glm::abs(glm::vec3(m[2])) * half.z;
        out.Add(middle - reach);
        out.Add(middle + reach);
    };
    if (!mesh.rigid_box.Empty()) {
        add(item.transform, mesh.rigid_box);
    }
    for (size_t bone = 0; bone < mesh.bone_boxes.size(); ++bone) {
        if (mesh.bone_boxes[bone].Empty()) {
            continue;
        }
        if (posed && bone >= item.skin.size()) {
            return false;
        }
        add(posed ? item.transform * item.skin[bone] : item.transform, mesh.bone_boxes[bone]);  // not posed: drawn without its pose
    }
    lo = out.lo;
    hi = out.hi;
    return !out.Empty() && std::isfinite(lo.x + lo.y + lo.z + hi.x + hi.y + hi.z);
}

// The part of a shadow view's atlas tile a moving caster can draw into, with a margin of a few texels. False: it cannot reach the tile at all. The
// caster is the box around its drawn vertices. Spot: the box's corners through the light's projection; the whole tile when one is at or behind the
// light. Point: a half of the double paraboloid map (shadow.vert), a stereographic projection of directions: the cone of directions to the box's
// sphere becomes a disc, and the straight edges between projected vertices stay inside it.
bool SceneRenderer::CasterArea(const ShadowView& sv, const gpu::View& view, const Draw& d, VkRect2D& area) {
    area = sv.rect;
    if (!d.posed_box) {
        return true;
    }
    glm::vec2 lo(1.0e30f);
    glm::vec2 hi(-1.0e30f);
    if (sv.frustum) {
        for (int p = 0; p < 5; ++p) {
            const glm::vec4& plane = sv.planes[p];
            const glm::vec3 inner(plane.x > 0.0f ? d.posed_hi.x : d.posed_lo.x, plane.y > 0.0f ? d.posed_hi.y : d.posed_lo.y,
                                  plane.z > 0.0f ? d.posed_hi.z : d.posed_lo.z);
            if (glm::dot(glm::vec3(plane), inner) + plane.w < -1.0e-3f) {
                return false;
            }
        }
        for (int c = 0; c < 8; ++c) {
            const glm::vec3 corner((c & 1) ? d.posed_hi.x : d.posed_lo.x, (c & 2) ? d.posed_hi.y : d.posed_lo.y,
                                   (c & 4) ? d.posed_hi.z : d.posed_lo.z);
            const glm::vec4 clip = view.view_projection * glm::vec4(corner, 1.0f);
            if (clip.w <= 1.0e-3f) {
                return true;
            }
            const glm::vec2 ndc = glm::vec2(clip.x, clip.y) / clip.w;
            lo = glm::min(lo, ndc);
            hi = glm::max(hi, ndc);
        }
    } else {
        if (glm::distance(glm::clamp(sv.center, d.posed_lo, d.posed_hi), sv.center) > sv.radius * 1.001f + 1.0e-3f) {
            return false;
        }
        const glm::vec3 c = glm::vec3(view.view * glm::vec4((d.posed_lo + d.posed_hi) * 0.5f, 1.0f));
        const float reach = glm::length(d.posed_hi - d.posed_lo) * 0.5f;
        const float distance = glm::length(c);
        if (distance <= reach * 1.02f + 1.0e-3f) {
            return true;  // the light is inside the sphere
        }
        const float open = std::asin(std::min(reach / distance, 1.0f));                         // half the cone's angle
        const float theta = std::acos(std::clamp(view.eye.w * c.z / distance, -1.0f, 1.0f));  // from this half's axis
        const float quarter = glm::half_pi<float>();
        if (theta - open > quarter + 0.02f) {
            return false;  // wholly in the other half
        }
        if (theta + open > quarter - 0.02f) {
            return true;  // across the seam
        }
        const float near_edge = std::tan((theta - open) * 0.5f);
        const float far_edge = std::tan((theta + open) * 0.5f);
        const float flat = std::sqrt(c.x * c.x + c.y * c.y);
        const glm::vec2 way = flat > 1.0e-6f ? glm::vec2(-c.x, -c.y) / flat : glm::vec2(1.0f, 0.0f);
        const glm::vec2 middle = way * ((near_edge + far_edge) * 0.5f);
        const glm::vec2 half((far_edge - near_edge) * 0.5f);
        lo = middle - half;
        hi = middle + half;
    }
    if (lo.x > 1.0f || lo.y > 1.0f || hi.x < -1.0f || hi.y < -1.0f) {
        return false;
    }
    constexpr int32_t kMargin = 3;
    const int32_t width = static_cast<int32_t>(sv.rect.extent.width);
    const int32_t height = static_cast<int32_t>(sv.rect.extent.height);
    const glm::vec2 size(static_cast<float>(width), static_cast<float>(height));
    const glm::vec2 a = (glm::clamp(lo, -1.0f, 1.0f) * 0.5f + 0.5f) * size;
    const glm::vec2 b = (glm::clamp(hi, -1.0f, 1.0f) * 0.5f + 0.5f) * size;
    const int32_t x0 = std::max(0, static_cast<int32_t>(std::floor(a.x)) - kMargin);
    const int32_t y0 = std::max(0, static_cast<int32_t>(std::floor(a.y)) - kMargin);
    const int32_t x1 = std::min(width, static_cast<int32_t>(std::ceil(b.x)) + kMargin);
    const int32_t y1 = std::min(height, static_cast<int32_t>(std::ceil(b.y)) + kMargin);
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    area = {{sv.rect.offset.x + x0, sv.rect.offset.y + y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
    return true;
}

void SceneRenderer::RecordShadows(VkCommandBuffer cmd) {
    if (rt_active_ || rt_reflections_ || rt_ao_active_ || rt_contact_active_) {
        RecordRayTracing(cmd);
    }
    if (rt_active_) {
        return;
    }
    if (shadow_views_.empty()) {
        return;
    }
    // Shadow cache, per atlas tile: a shadow view is drawn again only if its light changed (matrices, rectangle, bias, culling planes), if a caster
    // that reaches it changed (mesh, transform, visibility) or moved or is posed this frame. Views whose light and casters are the same as when
    // the tile was drawn keep the depth already in the atlas. The animated characters then only cost the views they are in.
    static const bool debug_shadow_filters = std::getenv("PT_SHADOW_EXCLUDE") || std::getenv("PT_SHADOW_SKIN_ONLY") || std::getenv("PT_SHADOW_NO_SKIN");
    static const bool shadow_cache = !debug_shadow_filters && (std::getenv("PT_SHADOW_CACHE") == nullptr || std::atoi(std::getenv("PT_SHADOW_CACHE")) != 0);
    const auto casts_into = [&](const ShadowView& sv, const Draw& d) {
        if (!d.sub->shadow || (d.hidden_views & sv.casters) != 0) {
            return false;
        }
        if (glm::length(d.mesh_center - sv.center) > sv.radius + d.mesh_radius) {
            return false;
        }
        return !(sv.frustum && !SphereInPlanes(d.mesh_center, d.mesh_radius, sv.planes));
    };
    // Per view: kept from the last frame, drawn in full, or (a moving caster reaches it) the static casters' depth restored from shadow_static_
    // or drawn and saved there, then the moving casters drawn on top. PT_SHADOW_STATIC=0: moving views are drawn in full every frame, as before.
    // Partial updates (PartialShadows): a restore copies back only the part of the tile that moving casters were drawn into since the static
    // casters were last whole there. Copying whole 1024x1024 tiles cost up to 2.3 ms a frame in the hallway (Switch Lite, GPU 921 MHz).
    const bool partial = PartialShadows();
    enum : uint8_t { kKeep, kFull, kSave, kRestore, kCopy };  // kCopy: a view with a base, see below
    std::vector<uint8_t> mode(shadow_views_.size(), kFull);
    std::vector<VkRect2D> copy_back(shadow_views_.size());  // kRestore: what to copy from shadow_static_
    const auto unite = [](VkRect2D& into, const VkRect2D& r) {
        if (into.extent.width == 0 || into.extent.height == 0) {
            into = r;
            return;
        }
        const int32_t x1 = std::max(into.offset.x + static_cast<int32_t>(into.extent.width), r.offset.x + static_cast<int32_t>(r.extent.width));
        const int32_t y1 = std::max(into.offset.y + static_cast<int32_t>(into.extent.height), r.offset.y + static_cast<int32_t>(r.extent.height));
        into.offset = {std::min(into.offset.x, r.offset.x), std::min(into.offset.y, r.offset.y)};
        into.extent = {static_cast<uint32_t>(x1 - into.offset.x), static_cast<uint32_t>(y1 - into.offset.y)};
    };
    uint32_t redrawn = static_cast<uint32_t>(shadow_views_.size());
    uint32_t restored = 0;
    shadow_moving_.clear();
    shadow_moving_count_ = 0;
    static const bool static_layer = std::getenv("PT_SHADOW_STATIC") == nullptr || std::atoi(std::getenv("PT_SHADOW_STATIC")) != 0;
    if (shadow_cache && static_layer && !shadow_static_.Valid()) {
        if (!CreateTarget(shadow_static_, kDepthTargetFormat, shadow_.Extent(),
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT)) {
            shadow_static_ = RenderTarget{};
        }
        for (ShadowTile& t : shadow_tiles_) {
            t.static_valid = false;
        }
    }
    const bool use_static = shadow_cache && static_layer && shadow_static_.Valid();
    const auto overlap = [](const VkRect2D& a, const VkRect2D& b) {
        return a.offset.x < b.offset.x + static_cast<int32_t>(b.extent.width) && b.offset.x < a.offset.x + static_cast<int32_t>(a.extent.width) &&
               a.offset.y < b.offset.y + static_cast<int32_t>(b.extent.height) && b.offset.y < a.offset.y + static_cast<int32_t>(a.extent.height);
    };
    std::vector<const GpuMesh*> moving_meshes;
    if (shadow_cache) {
        const VkImage atlas = shadow_.image.image;
        redrawn = 0;
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            const ShadowView& sv = shadow_views_[i];
            if (sv.base >= 0) {
                continue;  // after this loop
            }
            uint64_t hash = 1469598103934665603ull;
            const auto mix = [&hash](const void* data, size_t bytes) {
                const uint8_t* p = static_cast<const uint8_t*>(data);
                for (size_t k = 0; k < bytes; ++k) {
                    hash = (hash ^ p[k]) * 1099511628211ull;
                }
            };
            // PT_SHADOW_TRACE=1 (diagnostic): which input of the hash made a view redraw (light and view setup, the view matrices, or a caster)
            static const bool trace = std::getenv("PT_SHADOW_TRACE") != nullptr && std::atoi(std::getenv("PT_SHADOW_TRACE")) != 0;
            struct TraceCaster {
                const void* mesh;
                const void* sub;
                uint64_t place;  // transform and visibility
                uint64_t skin;   // what the cache keys the pose on: the skin hash, or skin_base with PT_SHADOW_SKIN_HASH=0
            };
            std::vector<TraceCaster> trace_casters;
            std::vector<const GpuMesh*> trace_moving;
            uint64_t trace_setup = 0;
            uint64_t trace_matrices = 0;
            // only what shapes the depth: not sv.light or sv.view, indices into this frame's lists that shift when lights come and go
            mix(&atlas, sizeof(atlas));
            mix(&sv.casters, sizeof(sv.casters));
            mix(&sv.rect, sizeof(sv.rect));
            mix(&sv.center, sizeof(sv.center));
            mix(&sv.radius, sizeof(sv.radius));
            mix(sv.planes, sizeof(sv.planes));
            mix(&sv.frustum, sizeof(sv.frustum));
            mix(&sv.bias_constant, sizeof(sv.bias_constant));
            mix(&sv.bias_slope, sizeof(sv.bias_slope));
            mix(&sv.cull, sizeof(sv.cull));
            trace_setup = hash;
            const gpu::View& sv_view = frame_->views[sv.view];  // only what shapes the shadow map (not jitter, exposure or temporal data)
            mix(&sv_view.view_projection, sizeof(sv_view.view_projection));
            mix(&sv_view.view, sizeof(sv_view.view));
            mix(&sv_view.projection_param, sizeof(sv_view.projection_param));
            mix(&sv_view.eye, sizeof(sv_view.eye));
            mix(&sv_view.shadow, sizeof(sv_view.shadow));
            trace_matrices = hash;
            bool moving = false;
            VkRect2D touched{};  // what the moving casters draw into this frame
            for (const Draw& d : draws_) {
                if (!casts_into(sv, d)) {
                    continue;
                }
                if (d.previous_model != gpu::kInvalid) {
                    VkRect2D area = sv.rect;
                    if (partial && !CasterArea(sv, sv_view, d, area)) {
                        continue;
                    }
                    unite(touched, area);
                    moving = true;
                    if (std::find(moving_meshes.begin(), moving_meshes.end(), d.mesh) == moving_meshes.end()) {
                        moving_meshes.push_back(d.mesh);
                    }
                    if (trace && std::find(trace_moving.begin(), trace_moving.end(), d.mesh) == trace_moving.end()) {
                        trace_moving.push_back(d.mesh);
                    }
                    continue;
                }
                mix(&d.mesh, sizeof(d.mesh));
                mix(&d.sub, sizeof(d.sub));
                mix(&d.transform, sizeof(d.transform));
                mix(&d.hidden_views, sizeof(d.hidden_views));
                // the pose, not its offset in this frame's skin list (the offset shifts whenever something earlier in the list starts or
                // stops moving); PT_SHADOW_SKIN_HASH=0 keys on the offset as before, for A/B runs
                static const bool skin_by_pose = std::getenv("PT_SHADOW_SKIN_HASH") == nullptr || std::atoi(std::getenv("PT_SHADOW_SKIN_HASH")) != 0;
                if (skin_by_pose) {
                    const bool skinned = d.skin_base != gpu::kInvalid;
                    mix(&skinned, sizeof(skinned));
                    mix(&d.skin_hash, sizeof(d.skin_hash));
                } else {
                    mix(&d.skin_base, sizeof(d.skin_base));
                }
                if (trace) {
                    uint64_t place = 1469598103934665603ull;
                    const auto mix_place = [&place](const void* data, size_t bytes) {
                        const uint8_t* p = static_cast<const uint8_t*>(data);
                        for (size_t k = 0; k < bytes; ++k) {
                            place = (place ^ p[k]) * 1099511628211ull;
                        }
                    };
                    mix_place(&d.transform, sizeof(d.transform));
                    mix_place(&d.hidden_views, sizeof(d.hidden_views));
                    trace_casters.push_back({d.mesh, d.sub, place, skin_by_pose ? d.skin_hash : d.skin_base});
                }
            }
            ShadowTile* tile = nullptr;
            for (ShadowTile& t : shadow_tiles_) {
                if (t.rect.offset.x == sv.rect.offset.x && t.rect.offset.y == sv.rect.offset.y && t.rect.extent.width == sv.rect.extent.width &&
                    t.rect.extent.height == sv.rect.extent.height) {
                    tile = &t;
                    break;
                }
            }
            if (!tile) {
                shadow_tiles_.push_back({sv.rect, 0, false});
                tile = &shadow_tiles_.back();
            }
            // without moving casters the hash covers everything in the view; with them it covers the static part (what shadow_static_ holds)
            const bool saved = use_static && tile->static_valid && tile->static_hash == hash;
            copy_back[i] = partial && tile->atlas_hash == hash ? tile->dirty : sv.rect;
            if (!moving) {
                // the moving casters have left: put back what they were drawn over instead of drawing every caster again
                mode[i] = tile->valid && tile->hash == hash ? kKeep : partial && saved ? kRestore : kFull;
                tile->valid = true;
            } else if (use_static) {
                // a light that changed since the last frame (the flashlight, a swinging lamp) is likely to change again: everything is drawn in one
                // go, and its static casters are saved once they have been the same for two frames
                const bool save = !partial || tile->seen_hash == hash;
                mode[i] = saved ? kRestore : save ? kSave : kFull;
                tile->static_hash = hash;
                tile->static_valid = saved || save;
                tile->valid = false;  // the atlas holds the moving casters too
            } else {
                mode[i] = kFull;
                tile->valid = false;
            }
            tile->hash = hash;
            tile->seen_hash = hash;
            if (mode[i] != kKeep) {
                tile->atlas_hash = hash;
                tile->dirty = !moving ? VkRect2D{} : mode[i] == kFull ? sv.rect : touched;
                ++tile->version;
                tile->copied = false;
                ++redrawn;
                restored += mode[i] == kRestore ? 1u : 0u;
                // a differently sized tile over the same atlas area no longer holds what its hash says
                for (ShadowTile& other : shadow_tiles_) {
                    if (&other != tile && overlap(other.rect, sv.rect)) {
                        other.valid = false;
                        other.atlas_hash = 0;
                        other.static_valid = other.static_valid && mode[i] != kSave;
                        other.copied = false;
                        ++other.version;
                    }
                }
            }
            if (trace) {
                struct TraceState {
                    uint64_t setup = 0;
                    uint64_t matrices = 0;
                    ShadowView sv{};
                    std::vector<TraceCaster> casters;
                    double last_log = -1.0e9;
                    uint32_t redraws = 0;
                    uint32_t restores = 0;
                    uint32_t frames = 0;
                };
                static std::vector<std::pair<uint64_t, TraceState>> states;
                const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(sv.rect.offset.x)) << 32) | static_cast<uint32_t>(sv.rect.offset.y);
                TraceState* state = nullptr;
                for (auto& entry : states) {
                    if (entry.first == key) {
                        state = &entry.second;
                        break;
                    }
                }
                if (!state) {
                    states.push_back({key, TraceState{}});
                    state = &states.back().second;
                    state->setup = ~trace_setup;
                }
                std::string why;
                if (state->setup != trace_setup) {
                    const ShadowView& a = state->sv;
                    std::string what;
                    if (std::memcmp(&a.rect, &sv.rect, sizeof(sv.rect)) != 0) what += " rect";
                    if (a.center != sv.center || a.radius != sv.radius) what += " sphere";
                    if (std::memcmp(a.planes, sv.planes, sizeof(sv.planes)) != 0 || a.frustum != sv.frustum) what += " planes";
                    if (a.bias_constant != sv.bias_constant || a.bias_slope != sv.bias_slope) what += " bias";
                    if (a.cull != sv.cull || a.casters != sv.casters) what += " cull";
                    why += std::format(" setup({}){}", what.empty() ? std::string("new") : what.substr(1), a.light != sv.light ? std::format(" light {} -> {}", a.light, sv.light) : "");
                } else if (state->matrices != trace_matrices) {
                    why += " view matrices";
                }
                const auto name = [](const void* mesh) { return static_cast<const GpuMesh*>(mesh)->name; };
                if (!trace_moving.empty()) {
                    why += " moving(";
                    for (size_t k = 0; k < trace_moving.size() && k < 4; ++k) {
                        why += (k ? ", " : "") + name(trace_moving[k]);
                    }
                    why += trace_moving.size() > 4 ? std::format(" +{})", trace_moving.size() - 4) : std::string(")");
                }
                if (state->casters.size() != trace_casters.size()) {
                    why += std::format(" casters {} -> {}", state->casters.size(), trace_casters.size());
                } else {
                    int shown = 0;
                    for (size_t k = 0; k < trace_casters.size(); ++k) {
                        const TraceCaster& a = state->casters[k];
                        const TraceCaster& b = trace_casters[k];
                        if (a.mesh != b.mesh || a.sub != b.sub) {
                            if (shown++ < 4) why += std::format(" order({} / {})", name(a.mesh), name(b.mesh));
                        } else if (a.place != b.place) {
                            if (shown++ < 4) why += std::format(" moved({})", name(b.mesh));
                        } else if (a.skin != b.skin) {
                            if (shown++ < 4) why += std::format(" skin({} {:x} -> {:x})", name(b.mesh), a.skin, b.skin);
                        }
                    }
                    if (shown > 4) why += std::format(" +{} more", shown - 4);
                }
                ++state->frames;
                state->redraws += mode[i] != kKeep ? 1u : 0u;
                state->restores += mode[i] == kRestore ? 1u : 0u;
                const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                if (mode[i] != kKeep && now - state->last_log >= 2.0) {
                    const SceneLight* src = sv.light < light_sources_.size() ? light_sources_[sv.light] : nullptr;
                    LogInfo("shadow trace: tile {},{} light '{}' ({} casters) redrawn {} of {} frames ({} over saved static depth):{}", sv.rect.offset.x,
                            sv.rect.offset.y, src ? src->name : std::string("?"), trace_casters.size(), state->redraws, state->frames, state->restores,
                            why.empty() ? std::string(" ?") : why);
                    state->last_log = now;
                    state->redraws = state->restores = state->frames = 0;
                }
                state->setup = trace_setup;
                state->matrices = trace_matrices;
                state->sv = sv;
                state->casters = std::move(trace_casters);
            }
        }
    }
    // Views with a base (BuildShadowViews): the main view's map of the same light, copied, then the casters only the mirror shows. What the tile
    // still holds from the last frame stays: only the part of the main view's map that changes this frame and the part those casters were drawn
    // into are copied again.
    if (shadow_cache) {
        const auto empty = [](const VkRect2D& r) { return r.extent.width == 0 || r.extent.height == 0; };
        const auto tile_at = [&](const VkRect2D& rect) {
            for (size_t k = 0; k < shadow_tiles_.size(); ++k) {
                const VkRect2D& r = shadow_tiles_[k].rect;
                if (r.offset.x == rect.offset.x && r.offset.y == rect.offset.y && r.extent.width == rect.extent.width && r.extent.height == rect.extent.height) {
                    return k;
                }
            }
            shadow_tiles_.push_back({rect, 0, false});
            return shadow_tiles_.size() - 1;
        };
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            const ShadowView& sv = shadow_views_[i];
            if (sv.base < 0) {
                continue;
            }
            const size_t base = static_cast<size_t>(sv.base);
            const ShadowView& from = shadow_views_[base];
            const size_t from_index = tile_at(from.rect);
            ShadowTile& tile = shadow_tiles_[tile_at(sv.rect)];
            const ShadowTile& source = shadow_tiles_[from_index];
            const auto here = [&](VkRect2D r) {  // from the main view's tile to this one
                r.offset = {r.offset.x - from.rect.offset.x + sv.rect.offset.x, r.offset.y - from.rect.offset.y + sv.rect.offset.y};
                return r;
            };
            VkRect2D changed{};  // of the main view's tile, this frame
            if (mode[base] == kRestore) {
                changed = copy_back[base];
                if (!empty(source.dirty)) {
                    unite(changed, source.dirty);
                }
            } else if (mode[base] != kKeep) {
                changed = from.rect;
            }
            uint64_t still = 1469598103934665603ull;
            const auto mix = [&still](const void* data, size_t bytes) {
                const uint8_t* p = static_cast<const uint8_t*>(data);
                for (size_t k = 0; k < bytes; ++k) {
                    still = (still ^ p[k]) * 1099511628211ull;
                }
            };
            bool moving = false;
            VkRect2D touched{};
            for (const Draw& d : draws_) {
                if ((d.hidden_views & 1u) == 0 || !casts_into(sv, d)) {
                    continue;
                }
                VkRect2D area = sv.rect;
                if (partial && !CasterArea(sv, frame_->views[sv.view], d, area)) {
                    continue;
                }
                unite(touched, area);
                if (d.previous_model != gpu::kInvalid) {
                    moving = true;
                    continue;
                }
                mix(&d.mesh, sizeof(d.mesh));
                mix(&d.sub, sizeof(d.sub));
                mix(&d.transform, sizeof(d.transform));
                mix(&d.skin_hash, sizeof(d.skin_hash));
            }
            const uint32_t before = source.version - (mode[base] != kKeep ? 1u : 0u);
            const bool follows = tile.copied && tile.copied_from.x == from.rect.offset.x && tile.copied_from.y == from.rect.offset.y && tile.copied_version == before;
            if (follows && empty(changed) && !moving && tile.copied_hash == still) {
                mode[i] = kKeep;
                continue;
            }
            mode[i] = kCopy;
            copy_back[i] = sv.rect;
            if (follows) {
                copy_back[i] = empty(changed) ? VkRect2D{} : here(changed);
                if (!empty(tile.copied_dirty)) {
                    unite(copy_back[i], tile.copied_dirty);
                }
            }
            tile.copied = true;
            tile.copied_from = from.rect.offset;
            tile.copied_version = source.version;
            tile.copied_hash = still;
            tile.copied_dirty = touched;
            tile.valid = false;
            tile.hash = tile.seen_hash = tile.atlas_hash = 0;
            ++tile.version;
            ++redrawn;
            ++restored;
            for (ShadowTile& other : shadow_tiles_) {
                if (&other != &tile && overlap(other.rect, sv.rect)) {
                    other.valid = false;
                    other.atlas_hash = 0;
                    other.copied = false;
                    ++other.version;
                }
            }
        }
    }
    shadow_moving_count_ = static_cast<uint32_t>(moving_meshes.size());
    for (size_t k = 0; k < moving_meshes.size() && k < 6; ++k) {
        shadow_moving_ += (k ? ", " : " (") + moving_meshes[k]->name;
    }
    if (!moving_meshes.empty()) {
        shadow_moving_ += moving_meshes.size() > 6 ? std::format(" +{})", moving_meshes.size() - 6) : std::string(")");
    }
    stats_.shadow_cached = redrawn == 0;
    stats_.shadow_cache_why = redrawn;
    stats_.shadow_restored = restored;
    if (redrawn == 0) {
        return;
    }
    uint32_t rows = 0;
    for (const ShadowView& sv : shadow_views_) {
        rows = std::max(rows, static_cast<uint32_t>(sv.rect.offset.y) + sv.rect.extent.height);
    }
    // casters without alpha test go through the pipeline with no fragment shader (the fragment shader can discard, which costs the fast
    // depth-only path); alpha-tested ones keep shadow.frag
    static const bool split_shadow = std::getenv("PT_SHADOW_SPLIT") != nullptr && std::atoi(std::getenv("PT_SHADOW_SPLIT")) != 0;  // opt-in: no gain measured
    const bool use_split = split_shadow && shadow_depth_only_ != VK_NULL_HANDLE;
    uint32_t shadow_draw_count = 0;
    uint32_t shadow_triangle_count = 0;
    // which: 0 every caster, 1 the static ones, 2 the moving ones, 3 those the main view does not show
    const auto draw_view = [&](const ShadowView& sv, int which) {
        SetViewport(cmd, sv.rect);
        vkCmdSetDepthBias(cmd, sv.bias_constant, 0.0f, sv.bias_slope);
        const uint8_t casters = sv.casters;
        for (int stage = 0; stage < (use_split ? 2 : 1); ++stage) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, (!use_split || stage == 1) ? shadow_pipeline_ : shadow_depth_only_);
            for (const Draw& d : draws_) {
                if (!d.sub->shadow || (d.hidden_views & casters) != 0) {
                    continue;
                }
                if (which == 3 ? (d.hidden_views & 1u) == 0 : which != 0 && (d.previous_model != gpu::kInvalid) != (which == 2)) {
                    continue;
                }
                if (use_split && ((textures_->MaterialFlags(d.material) & gpu::kMatAlphaTest) != 0) != (stage == 1)) {
                    continue;
                }
                if (static const char* exclude = std::getenv("PT_SHADOW_EXCLUDE"); exclude && d.mesh->name.find(exclude) != std::string::npos) {
                    continue;
                }
                if (static const bool skin_shadow_only = std::getenv("PT_SHADOW_SKIN_ONLY") != nullptr; skin_shadow_only && !d.sub->skinned) {
                    continue;
                }
                if (static const bool no_skin_shadow = std::getenv("PT_SHADOW_NO_SKIN") != nullptr; no_skin_shadow && d.sub->skinned) {
                    continue;
                }
                if (glm::length(d.mesh_center - sv.center) > sv.radius + d.mesh_radius) {
                    continue;
                }
                if (sv.frustum && !SphereInPlanes(d.mesh_center, d.mesh_radius, sv.planes)) {
                    continue;
                }
                if (VkRect2D area; partial && which >= 2 && !CasterArea(sv, frame_->views[sv.view], d, area)) {
                    continue;
                }
                DrawMesh(cmd, d, sv.view, 0, false, false, nullptr, sv.cull, true);
                ++shadow_draw_count;
                shadow_triangle_count += d.sub->index_count / 3;
            }
        }
    };
    const auto clear_view = [&](const ShadowView& sv) {
        VkClearAttachment clear{VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}};
        clear.clearValue.depthStencil = {0.0f, 0};
        const VkClearRect clear_rect{sv.rect, 0, 1};
        vkCmdClearAttachments(cmd, 1, &clear, 1, &clear_rect);
    };
    bool first_pass = false;
    bool second_pass = false;
    for (uint8_t m : mode) {
        first_pass = first_pass || m == kFull || m == kSave;
        second_pass = second_pass || m == kSave || m == kRestore;
    }
    UseTargets(cmd, {{&shadow_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
    if (first_pass) {
        BeginPass(cmd, {shadow_.Extent().width, rows}, {}, &shadow_, false, !shadow_cache);
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            if (mode[i] == kFull) {
                if (shadow_cache) {
                    clear_view(shadow_views_[i]);
                }
                draw_view(shadow_views_[i], 0);
            } else if (mode[i] == kSave) {
                clear_view(shadow_views_[i]);
                draw_view(shadow_views_[i], 1);
            }
        }
        vkCmdEndRendering(cmd);
    }
    if (second_pass) {
        std::vector<VkImageCopy> save;
        std::vector<VkImageCopy> restore;
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            if (mode[i] != kSave && mode[i] != kRestore) {
                continue;
            }
            const VkRect2D& r = mode[i] == kRestore ? copy_back[i] : shadow_views_[i].rect;
            if (r.extent.width == 0 || r.extent.height == 0) {
                continue;  // nothing moving was drawn into the tile since
            }
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            region.dstSubresource = region.srcSubresource;
            region.srcOffset = {r.offset.x, r.offset.y, 0};
            region.dstOffset = region.srcOffset;
            region.extent = {r.extent.width, r.extent.height, 1};
            (mode[i] == kSave ? save : restore).push_back(region);
        }
        // the saved and restored areas are different tiles, so both copies can run back to back
        if (!save.empty() || !restore.empty()) {
            UseTargets(cmd, {{&shadow_, VK_IMAGE_LAYOUT_GENERAL}, {&shadow_static_, VK_IMAGE_LAYOUT_GENERAL}});
        }
        if (!save.empty()) {
            vkCmdCopyImage(cmd, shadow_.image.image, VK_IMAGE_LAYOUT_GENERAL, shadow_static_.image.image, VK_IMAGE_LAYOUT_GENERAL,
                           static_cast<uint32_t>(save.size()), save.data());
        }
        if (!restore.empty()) {
            vkCmdCopyImage(cmd, shadow_static_.image.image, VK_IMAGE_LAYOUT_GENERAL, shadow_.image.image, VK_IMAGE_LAYOUT_GENERAL,
                           static_cast<uint32_t>(restore.size()), restore.data());
        }
        UseTargets(cmd, {{&shadow_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
        BeginPass(cmd, {shadow_.Extent().width, rows}, {}, &shadow_, false, false);
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            if (mode[i] == kSave || mode[i] == kRestore) {
                draw_view(shadow_views_[i], 2);
            }
        }
        vkCmdEndRendering(cmd);
    }
    if (std::find(mode.begin(), mode.end(), kCopy) != mode.end()) {
        std::vector<VkImageCopy> regions;
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            const VkRect2D& r = copy_back[i];
            if (mode[i] != kCopy || r.extent.width == 0 || r.extent.height == 0) {
                continue;
            }
            const VkOffset2D& to = shadow_views_[i].rect.offset;
            const VkOffset2D& from = shadow_views_[static_cast<size_t>(shadow_views_[i].base)].rect.offset;
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            region.dstSubresource = region.srcSubresource;
            region.srcOffset = {r.offset.x - to.x + from.x, r.offset.y - to.y + from.y, 0};
            region.dstOffset = {r.offset.x, r.offset.y, 0};
            region.extent = {r.extent.width, r.extent.height, 1};
            regions.push_back(region);
        }
        if (!regions.empty()) {
            UseTargets(cmd, {{&shadow_, VK_IMAGE_LAYOUT_GENERAL}});
            vkCmdCopyImage(cmd, shadow_.image.image, VK_IMAGE_LAYOUT_GENERAL, shadow_.image.image, VK_IMAGE_LAYOUT_GENERAL,
                           static_cast<uint32_t>(regions.size()), regions.data());
            UseTargets(cmd, {{&shadow_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
        }
        BeginPass(cmd, {shadow_.Extent().width, rows}, {}, &shadow_, false, false);
        for (size_t i = 0; i < shadow_views_.size(); ++i) {
            if (mode[i] == kCopy) {
                draw_view(shadow_views_[i], 3);
            }
        }
        vkCmdEndRendering(cmd);
    }
    stats_.shadow_draws = shadow_draw_count;
    stats_.shadow_triangles = shadow_triangle_count;
    UseTargets(cmd, {{&shadow_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
}

void SceneRenderer::RecordGBuffer(VkCommandBuffer cmd, const ViewSetup& view) {
    UseTargets(cmd, {{&albedo_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&normal_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&material_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, ViewArea(view), {{&albedo_, true, {}}, {&normal_, true, {}}, {&material_, true, {}}}, &depth_, false, true);
    CropToView(cmd, view, 1);
    uint32_t debug_flags = 0;
    if (debug_view == DebugView::UV0) {
        debug_flags = 2;
    } else if (debug_view == DebugView::VertexColor) {
        debug_flags = 3;
    }
    const glm::vec4 aux[2] = {glm::vec4(0.0f), glm::vec4(0.0f, 0.0f, 0.0f, static_cast<float>(reflection_cube_))};
    // Opaque draws that cannot discard (no alpha test, no directive alpha, no fade-out tint: the only things that make gbuffer.frag discard)
    // go first, nearest first, through the pipeline without a kill instruction: the depth test runs before the shader, so the geometry
    // behind them is rejected instead of shaded. The rest keep the discarding shader.
    static const bool early_z = std::getenv("PT_GBUFFER_EARLY") == nullptr || std::atoi(std::getenv("PT_GBUFFER_EARLY")) != 0;
    gbuffer_safe_.clear();
    gbuffer_rest_.clear();
    for (const Draw& d : draws_) {
        if (d.sub->pass != RenderPass::Opaque || d.sub->kind != gpu::kKindDeferred || !Visible(d, view)) {
            continue;
        }
        const bool cannot_discard = (textures_->MaterialFlags(d.material) & (gpu::kMatAlphaTest | gpu::kMatDirectiveAlpha)) == 0 && d.tint.a >= 1.0f &&
                                    d.tint.a <= 1.5f;
        (early_z && gbuffer_early_ && cannot_discard ? gbuffer_safe_ : gbuffer_rest_).push_back(&d);
    }
    // Nearest first, on keys computed once. A draw whose bounds are not finite gives a NaN key, and a comparison with NaN is not a strict
    // weak ordering: std::sort may then walk past the start of the array and read neighbouring memory. Such draws sort last.
    gbuffer_order_.clear();
    for (const Draw* d : gbuffer_safe_) {
        float key = glm::distance(d->mesh_center, view.eye) - d->mesh_radius;
        if (!std::isfinite(key)) {
            static uint32_t reported = 0;
            if (reported < 8) {
                ++reported;
                LogError("gbuffer: draw with bounds that are not finite (center {:.3f} {:.3f} {:.3f}, radius {:.3f}, material {}, skin base {}, "
                         "translation {:.3f} {:.3f} {:.3f}); drawn last",
                         d->center.x, d->center.y, d->center.z, d->radius, d->material, d->skin_base, d->transform[3].x, d->transform[3].y,
                         d->transform[3].z);
            }
            key = std::numeric_limits<float>::max();
        }
        gbuffer_order_.emplace_back(key, d);
    }
    // stable: the pieces of a model, which have the same key, keep their order whatever else is drawn. Where two of them lie on top of each other
    // the later one shows, and that must not change with the view.
    std::stable_sort(gbuffer_order_.begin(), gbuffer_order_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < gbuffer_order_.size(); ++i) {
        gbuffer_safe_[i] = gbuffer_order_[i].second;
    }
    if (!gbuffer_safe_.empty()) {
        // One early-Z pipeline per material flag set (constant_id 0/1 of gbuffer_main.glsl: no run-time flag branches, no fetches the material does
        // not use, no tear path). Built on first use, one at a time on a worker thread (PT_GBUFFER_ASYNC=0: in the frame, one per frame); the
        // generic early pipeline stands in until then.
        static const bool variants = std::getenv("PT_GBUFFER_VARIANTS") == nullptr || std::atoi(std::getenv("PT_GBUFFER_VARIANTS")) != 0;
        static const bool async_build = std::getenv("PT_GBUFFER_ASYNC") == nullptr || std::atoi(std::getenv("PT_GBUFFER_ASYNC")) != 0;
        if (gbuffer_building_ && gbuffer_build_done_.load(std::memory_order_acquire)) {
            gbuffer_builder_.Join();
            gbuffer_variants_[gbuffer_build_flags_] = gbuffer_build_result_;
            gbuffer_build_result_ = VK_NULL_HANDLE;
            gbuffer_building_ = false;
            stats_.gbuffer_variants = static_cast<uint32_t>(gbuffer_variants_.size());
        }
        VkPipeline bound = gbuffer_early_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound);
        bool built = false;
        for (const Draw* d : gbuffer_safe_) {
            VkPipeline wanted = gbuffer_early_;
            if (variants) {
                const uint32_t flags = textures_->MaterialFlags(d->material);
                auto it = gbuffer_variants_.find(flags);
                if (it == gbuffer_variants_.end() && !built && !gbuffer_building_) {
                    PipelineDesc desc = gbuffer_early_desc_;
                    desc.specialize = true;
                    desc.spec_flags = flags;
                    desc.spec_mode = 15;  // flags from the constant, no fade, no tear, no alpha test
                    if (async_build) {
                        gbuffer_build_flags_ = flags;
                        gbuffer_build_done_.store(false, std::memory_order_relaxed);
                        gbuffer_building_ = true;
                        gbuffer_builder_.Start([this, desc] {
                            const auto start = std::chrono::steady_clock::now();
                            gbuffer_build_result_ = CreateGraphicsPipeline(device_, desc);
                            LogInfo("gbuffer: variant {:#x} built in {:.1f} ms (worker thread)", desc.spec_flags,
                                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
                            gbuffer_build_done_.store(true, std::memory_order_release);
                        });
                    } else {
                        const auto start = std::chrono::steady_clock::now();
                        it = gbuffer_variants_.emplace(flags, CreateGraphicsPipeline(device_, desc)).first;
                        stats_.gbuffer_variants = static_cast<uint32_t>(gbuffer_variants_.size());
                        LogInfo("gbuffer: variant {:#x} built in {:.1f} ms (in the frame)", flags,
                                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
                    }
                    built = true;
                }
                if (it != gbuffer_variants_.end() && it->second) {
                    wanted = it->second;
                }
            }
            if (wanted != bound) {
                bound = wanted;
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound);
            }
            DrawMesh(cmd, *d, view.index, debug_flags, view.mirrored, false, aux);
        }
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbuffer_);
    for (const Draw* d : gbuffer_rest_) {
        DrawMesh(cmd, *d, view.index, debug_flags, view.mirrored, false, aux);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, decal_);
    vkCmdSetDepthBias(cmd, 1.0f, 0.0f, 1.0f);
    for (const Draw& d : draws_) {
        if (d.sub->pass != RenderPass::Decal || d.sub->kind != gpu::kKindDeferred || !Visible(d, view)) {
            continue;
        }
        DrawMesh(cmd, d, view.index, debug_flags, view.mirrored, false, aux);
    }
    vkCmdEndRendering(cmd);
}

void SceneRenderer::RecordOcclusion(VkCommandBuffer cmd, const ViewSetup& view) {
    UseTargets(cmd, {{&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}, {&ao_[0], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, extent_, {{&ao_[0], false, {}}});
    gpu::PassPush push;
    push.ids = glm::uvec4(view.index, 0, 0, 0);
    push.f0 = glm::vec4(3.0f, 1.0f, 0.0f, 0.0f);
    push.f1 = glm::vec4(1.0f, 4.0f, 1.0f, 0.25f);
    push.f2 = glm::vec4(1.0f / 5.0f, 0.85f, std::min(camera_.far_plane, 100.0f + 150.0f), 1.0f / 150.0f);
    Fullscreen(cmd, occlusion_, push);
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&ao_[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {&ao_[1], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, extent_, {{&ao_[1], false, {}}});
    push.f0 = glm::vec4(0.45f, 0.0f, 0.0f, 0.0f);
    Fullscreen(cmd, occlusion_blur_, push);
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&ao_[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
}

bool SceneRenderer::EnsureAoTargets() {
    if (rt_ao_images_[0].Valid() && rt_ao_images_[0].Extent().width == extent_.width && rt_ao_images_[0].Extent().height == extent_.height) {
        return true;
    }
    vk::Context& ctx = renderer_->Context();
    vkDeviceWaitIdle(device_);
    for (RenderTarget& t : rt_ao_images_) {
        ctx.DestroyImage(t.image);
        t = RenderTarget{};
    }
    const VkFormat formats[RayTracing::kAoImages] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
                                                     VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT};
    VkImageView views[RayTracing::kAoImages]{};
    for (uint32_t i = 0; i < RayTracing::kAoImages; ++i) {
        if (!CreateTarget(rt_ao_images_[i], formats[i], extent_, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT)) {
            LogError("ray tracing: AO image creation failed at {}x{}", extent_.width, extent_.height);
            for (RenderTarget& t : rt_ao_images_) {
                ctx.DestroyImage(t.image);
                t = RenderTarget{};
            }
            return false;
        }
        views[i] = rt_ao_images_[i].image.view;
    }
    ctx.Submit([&](VkCommandBuffer cmd) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (uint32_t i = 0; i < RayTracing::kAoImages; ++i) {
            UseTargets(cmd, {{&rt_ao_images_[i], VK_IMAGE_LAYOUT_GENERAL}});
            const VkClearColorValue value = (i == 1 || i == 2) ? VkClearColorValue{} : VkClearColorValue{{1.0f, 1.0f, 1.0f, 1.0f}};
            vkCmdClearColorImage(cmd, rt_ao_images_[i].image.image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
        }
        UseTargets(cmd, {{&rt_ao_images_[0], VK_IMAGE_LAYOUT_GENERAL}});
    });
    rt_->SetAoImages(views);
    rt_ao_history_ = false;
    LogInfo("ray tracing: ambient occlusion images {}x{}", extent_.width, extent_.height);
    return true;
}

void SceneRenderer::RecordRtAmbientOcclusion(VkCommandBuffer cmd, const ViewSetup& view) {
    const gpu::View& v = frame_->views[view.index];
    const bool cut = glm::distance(rt_ao_previous_eye_, view.eye) > kCameraCutDistance;
    const uint32_t previous = rt_ao_written_;
    gpu::PassPush push;
    push.ids = glm::uvec4(view.index, static_cast<uint32_t>(frame_counter_ & 0xFFFFFFu), std::getenv("PT_RT_AO_RAYS")?rt_ao_rays_:2u << std::clamp(graphics.ray_quality,0,2), 0);
    push.f0 = glm::vec4(rt_ao_reach_, rt_ao_frames_, 0.0f, 0.0f);
    push.m = rt_ao_previous_;
    BindSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE);
    const VkDescriptorSet rt_set = rt_->Set(renderer_->FrameIndex());
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt_->Layout(), 2, 1, &rt_set, 0, nullptr);
    const uint32_t groups_x = (extent_.width + 7) / 8;
    const uint32_t groups_y = (extent_.height + 7) / 8;
    UseTargets(cmd, {{&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}, {&normal_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt_ao_trace_);
    PushConstants(cmd, &push, sizeof(push));
    vkCmdDispatch(cmd, groups_x, groups_y, 1);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt_ao_filter_);
    for (uint32_t pass = 0; pass < 3; ++pass) {
        UseTargets(cmd, {{&rt_ao_images_[0], VK_IMAGE_LAYOUT_GENERAL}, {&rt_ao_images_[1], VK_IMAGE_LAYOUT_GENERAL},
                         {&rt_ao_images_[2], VK_IMAGE_LAYOUT_GENERAL}, {&rt_ao_images_[3], VK_IMAGE_LAYOUT_GENERAL}});
        push.ids.z = pass;
        push.ids.w = previous | (rt_ao_history_ && !cut ? 0u : 2u);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDispatch(cmd, groups_x, groups_y, 1);
    }
    UseTargets(cmd, {{&rt_ao_images_[4], VK_IMAGE_LAYOUT_GENERAL}});
    BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
    rt_ao_written_ = previous ^ 1u;
    rt_ao_history_ = true;
    rt_ao_previous_ = v.view_projection;
    rt_ao_previous_eye_ = view.eye;
    rt_ao_ready_ = true;
}

void SceneRenderer::RecordLighting(VkCommandBuffer cmd, const ViewSetup& view) {
    const VkCullModeFlags cull = view.mirrored ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
    const bool probes = toggles.probes && probe_count_ > 0;
    const bool lights = toggles.lights && debug_view != DebugView::Ambient;
    const VkExtent2D area = ViewArea(view);
    static const bool legacy_resolve = [] {
        const char* v = std::getenv("PT_SH_RESOLVE");
        return v && std::string_view(v) == "legacy";
    }();
    const bool ao = rt_ao_ready_ && view.index == main_view_.index;
    const bool shrink = !up_.enabled && !ao && !legacy_resolve;
    const bool contact = rt_contact_active_ && view.index == main_view_.index;
    const bool single_pass = toggles.light_single_pass && light_all_ != VK_NULL_HANDLE && !(rt_active_ || contact);
    // half-resolution lights: the lights are evaluated for one pixel of each 2x2 block (the sample the probe shrink mode uses) into two half-size
    // targets; light_resolve.frag then brings them to full size with depth and normal aware weights, together with the probes. Needs the probe
    // shrink mode. With it the probes can also be accumulated at a quarter of the pixels (smooth spherical-harmonic light, upsampled by depth).
    const bool half_lights = toggles.light_half_res && single_pass && lights && light_count_ > 0 && shrink && light_all_half_ != VK_NULL_HANDLE &&
                             light_resolve_ != VK_NULL_HANDLE;
    const bool quarter_probes = half_lights && probes && toggles.probe_quarter_res;
    const uint32_t probe_divisor = quarter_probes ? 4u : (shrink ? 2u : 1u);
    const VkExtent2D acc_area{(area.width + probe_divisor - 1) / probe_divisor, (area.height + probe_divisor - 1) / probe_divisor};
    const VkExtent2D half_area{(area.width + 1) / 2, (area.height + 1) / 2};
    const bool timed = view.index == main_view_.index;  // timestamps 12-14 split the main view's lighting pass (written every frame)
    if (timed) {
        Stamp(cmd, 12);
    }
    auto draw_probes = [&](uint32_t shrink_flag) {
        // the probes in view go to probe_list.frag as a list (one full-screen draw per 56); the ray traced AO variant and PT_PROBE_LIST=0 draw
        // one box per probe with probe.frag, the same light
        static const bool list_off = std::getenv("PT_PROBE_LIST") != nullptr && std::atoi(std::getenv("PT_PROBE_LIST")) == 0;
        const bool as_list = toggles.probe_list && !list_off && !ao && probe_list_ != VK_NULL_HANDLE;
        std::vector<uint32_t> in_view;
        if (as_list) {
            in_view.reserve(probe_count_);
        } else if (ao) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, probe_ao_);
            const VkDescriptorSet rt_set = rt_->Set(renderer_->FrameIndex());
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rt_->Layout(), 2, 1, &rt_set, 0, nullptr);
        } else {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, probe_);
        }
        vkCmdSetCullMode(cmd, as_list ? VK_CULL_MODE_NONE : cull);
        for (uint32_t i = 0; i < probe_count_; ++i) {
            const SceneProbe& p = lighting_->probes[probe_order_[i]];
            // a probe whose box is entirely outside the view contributes to no pixel: its bounding sphere (the box's half-extent vector is at least
            // as long as any corner's distance from the centre) is tested against the view's planes
            static const bool cull_probes = std::getenv("PT_PROBE_CULL") == nullptr || std::atoi(std::getenv("PT_PROBE_CULL")) != 0;
            if (cull_probes) {
                const glm::mat3 b(p.box_world);
                const float radius = glm::length(glm::abs(b[0]) + glm::abs(b[1]) + glm::abs(b[2])) * 1.02f + 0.05f;
                if (!SphereInPlanes(glm::vec3(p.box_world[3]), radius, view.planes) ||
                    (view.crop.extent.width != 0 && !SphereInPlanes(glm::vec3(p.box_world[3]), radius, view.crop_planes))) {
                    continue;
                }
            }
            if (as_list) {
                in_view.push_back(i);
                continue;
            }
            gpu::PassPush push;
            push.ids = glm::uvec4(view.index, i, shrink_flag, 0);
            push.m = p.box_world;
            PushConstants(cmd, &push, sizeof(push));
            vkCmdDraw(cmd, 36, 1, 0, 0);
        }
        if (as_list && !in_view.empty()) {
            struct ProbeListPush {
                glm::uvec4 ids;
                glm::uvec4 list[7];
            };
            static_assert(sizeof(ProbeListPush) == 128, "the probe list must fit the push constants exactly");
            constexpr size_t kPerDraw = 56;  // probe_list_sg.frag keeps its entries in a 64-bit mask
            const bool by_subgroup = toggles.probe_subgroup && probe_list_sg_ != VK_NULL_HANDLE;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, by_subgroup ? probe_list_sg_ : probe_list_);
            if (view.index == main_view_.index) {
                stats_.probe_subgroup = by_subgroup;
            }
            for (size_t first = 0; first < in_view.size(); first += kPerDraw) {
                const size_t count = std::min(kPerDraw, in_view.size() - first);
                ProbeListPush push{};
                push.ids = glm::uvec4(view.index, static_cast<uint32_t>(count), shrink_flag, 0u);
                for (size_t k = 0; k < count; ++k) {
                    push.list[k / 8][static_cast<int>((k / 2) % 4)] |= in_view[first + k] << ((k & 1) != 0 ? 16u : 0u);
                }
                PushConstants(cmd, &push, sizeof(push));
                vkCmdDraw(cmd, 3, 1, 0, 0);
            }
        }
        if (view.index == main_view_.index) {
            stats_.probes_in_view = as_list ? static_cast<uint32_t>(in_view.size()) : 0u;
        }
    };
    if (probes) {
        UseTargets(cmd, {{&normal_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                         {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                         {&probe_acc_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
        VkClearColorValue transmittance{};
        transmittance.float32[3] = 1.0f;
        BeginPass(cmd, acc_area, {{&probe_acc_, true, transmittance}});
        CropToView(cmd, view, probe_divisor);
        draw_probes(quarter_probes ? 2u : (shrink ? 1u : 0u));
        vkCmdEndRendering(cmd);
        UseTargets(cmd, {{&probe_acc_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    }
    if (timed) {
        Stamp(cmd, 13);
    }
    // one full-screen pass over a list of lights: the same visibility and shadow choices as the per-light loop below, packed two to a word
    // (bits 0-11 the light index, bit 12 shadows on) into the push constants, 56 lights a draw (more are drawn in chunks, added)
    auto draw_light_list = [&](VkPipeline pipeline, VkPipeline lean_pipeline = VK_NULL_HANDLE) {
        std::vector<uint32_t> entries;
        std::vector<uint32_t> lean_entries;
        entries.reserve(light_count_);
        for (uint32_t i = 0; i < light_count_; ++i) {
            const SceneLight& l = *light_sources_[i];
            if ((l.hidden_views & view.view_bit) != 0) {
                continue;
            }
            const uint32_t mirror_light = mirror_shadow_lights_[i];
            const bool has_shadow = view.view_bit == 2 ? mirror_light != gpu::kInvalid : (light_shadow_views_[i] & view.view_bit) != 0;
            const uint32_t light_index = view.view_bit == 2 && has_shadow ? mirror_light : i;
            const uint32_t packed = (light_index & 0xFFFu) | (toggles.shadows && has_shadow ? 0x1000u : 0u);
            // a light with no shadow and no mask (info.x: shadow tile, info.y / info.w: mask) takes the lean shader
            const glm::ivec4& info = frame_->lights[light_index].info;
            const bool lean = lean_pipeline != VK_NULL_HANDLE && (packed & 0x1000u) == 0 && info.y < 0 && info.w <= 0;
            (lean ? lean_entries : entries).push_back(packed);
        }
        vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
        constexpr size_t kPerDraw = 56;
        static const uint32_t debug_flags = [] {  // measurement switches of light_all.frag (see lighting.glsl)
            const char* v = std::getenv("PT_LIGHT_FLAGS");
            return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0u;
        }();
        struct LightListPush {
            glm::uvec4 ids;
            glm::uvec4 list[7];
        };
        static_assert(sizeof(LightListPush) == 128, "the light list must fit the push constants exactly");
        const auto submit = [&](VkPipeline use, const std::vector<uint32_t>& list) {
            if (list.empty()) {
                return;
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, use);
            for (size_t first = 0; first < list.size(); first += kPerDraw) {
                const size_t count = std::min(kPerDraw, list.size() - first);
                LightListPush push{};
                push.ids = glm::uvec4(view.index, static_cast<uint32_t>(count), debug_flags, 0u);
                for (size_t k = 0; k < count; ++k) {
                    push.list[k / 8][static_cast<int>((k / 2) % 4)] |= list[first + k] << ((k & 1) != 0 ? 16u : 0u);
                }
                PushConstants(cmd, &push, sizeof(push));
                vkCmdDraw(cmd, 3, 1, 0, 0);
            }
        };
        submit(pipeline, entries);
        submit(lean_pipeline, lean_entries);
    };
    // Tile culling for the half-resolution light pass: each light's world box (LightGridBox: cone and area aware) is projected to the screen and
    // marked in the 32x32 half-resolution-pixel tiles it can reach; runs of tiles with the same set of lights are drawn with one scissored
    // full-screen triangle and only those lights in the list. The shader is unchanged, so the image is the same; pixels simply skip lights that
    // cannot reach them. A box that crosses the camera plane covers every tile.
    auto draw_light_tiles = [&](VkPipeline pipeline) {
        struct Entry {
            uint32_t packed;
            uint32_t source;
        };
        std::vector<Entry> entries;
        entries.reserve(light_count_);
        for (uint32_t i = 0; i < light_count_; ++i) {
            const SceneLight& l = *light_sources_[i];
            if ((l.hidden_views & view.view_bit) != 0) {
                continue;
            }
            const uint32_t mirror_light = mirror_shadow_lights_[i];
            const bool has_shadow = view.view_bit == 2 ? mirror_light != gpu::kInvalid : (light_shadow_views_[i] & view.view_bit) != 0;
            const uint32_t light_index = view.view_bit == 2 && has_shadow ? mirror_light : i;
            entries.push_back({(light_index & 0xFFFu) | (toggles.shadows && has_shadow ? 0x1000u : 0u), i});
        }
        if (entries.empty()) {
            return;
        }
        if (entries.size() > 64 || light_boxes_.size() < light_count_) {
            draw_light_list(pipeline);
            return;
        }
        constexpr uint32_t kTile = 32;
        const uint32_t tiles_x = (half_area.width + kTile - 1) / kTile;
        const uint32_t tiles_y = (half_area.height + kTile - 1) / kTile;
        std::vector<uint64_t> mask(static_cast<size_t>(tiles_x) * tiles_y, 0);
        const glm::mat4 view_projection = view.projection * view.view;
        const float width = static_cast<float>(half_area.width);
        const float height = static_cast<float>(half_area.height);
        for (size_t k = 0; k < entries.size(); ++k) {
            const LightBox& box = light_boxes_[entries[k].source];
            glm::vec2 lo(1.0e30f);
            glm::vec2 hi(-1.0e30f);
            bool crosses = false;
            for (int c = 0; c < 8 && !crosses; ++c) {
                const glm::vec3 corner((c & 1) ? box.hi.x : box.lo.x, (c & 2) ? box.hi.y : box.lo.y, (c & 4) ? box.hi.z : box.lo.z);
                const glm::vec4 clip = view_projection * glm::vec4(corner, 1.0f);
                if (clip.w <= 0.01f) {
                    crosses = true;
                    break;
                }
                const glm::vec2 pixel = (glm::vec2(clip.x, clip.y) / clip.w * 0.5f + 0.5f) * glm::vec2(width, height);
                lo = glm::min(lo, pixel);
                hi = glm::max(hi, pixel);
            }
            int32_t x0 = 0;
            int32_t y0 = 0;
            int32_t x1 = static_cast<int32_t>(tiles_x) - 1;
            int32_t y1 = static_cast<int32_t>(tiles_y) - 1;
            if (!crosses) {
                if (hi.x < -1.0f || hi.y < -1.0f || lo.x > width + 1.0f || lo.y > height + 1.0f) {
                    continue;  // entirely off screen
                }
                x0 = std::max(0, static_cast<int32_t>(std::floor((lo.x - 2.0f) / kTile)));
                y0 = std::max(0, static_cast<int32_t>(std::floor((lo.y - 2.0f) / kTile)));
                x1 = std::min(x1, static_cast<int32_t>(std::floor((hi.x + 2.0f) / kTile)));
                y1 = std::min(y1, static_cast<int32_t>(std::floor((hi.y + 2.0f) / kTile)));
            }
            for (int32_t ty = y0; ty <= y1; ++ty) {
                for (int32_t tx = x0; tx <= x1; ++tx) {
                    mask[static_cast<size_t>(ty) * tiles_x + static_cast<size_t>(tx)] |= 1ull << k;
                }
            }
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
        constexpr size_t kPerDraw = 56;
        static const uint32_t debug_flags = [] {
            const char* v = std::getenv("PT_LIGHT_FLAGS");
            return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0u;
        }();
        struct LightListPush {
            glm::uvec4 ids;
            glm::uvec4 list[7];
        };
        static_assert(sizeof(LightListPush) == 128, "the light list must fit the push constants exactly");
        uint32_t draws = 0;
        double work = 0.0;
        for (uint32_t ty = 0; ty < tiles_y; ++ty) {
            uint32_t tx = 0;
            while (tx < tiles_x) {
                const uint64_t m = mask[static_cast<size_t>(ty) * tiles_x + tx];
                uint32_t end = tx + 1;
                while (end < tiles_x && mask[static_cast<size_t>(ty) * tiles_x + end] == m) {
                    ++end;
                }
                if (m != 0) {
                    VkRect2D scissor{{static_cast<int32_t>(tx * kTile), static_cast<int32_t>(ty * kTile)},
                                     {std::min(end * kTile, half_area.width) - tx * kTile, std::min((ty + 1) * kTile, half_area.height) - ty * kTile}};
                    vkCmdSetScissor(cmd, 0, 1, &scissor);
                    std::vector<uint32_t> packed;
                    for (size_t k = 0; k < entries.size(); ++k) {
                        if ((m >> k) & 1ull) {
                            packed.push_back(entries[k].packed);
                        }
                    }
                    work += static_cast<double>(scissor.extent.width) * scissor.extent.height * packed.size();
                    for (size_t first = 0; first < packed.size(); first += kPerDraw) {
                        const size_t count = std::min(kPerDraw, packed.size() - first);
                        LightListPush push{};
                        push.ids = glm::uvec4(view.index, static_cast<uint32_t>(count), debug_flags, 0u);
                        for (size_t k = 0; k < count; ++k) {
                            push.list[k / 8][static_cast<int>((k / 2) % 4)] |= packed[first + k] << ((k & 1) != 0 ? 16u : 0u);
                        }
                        PushConstants(cmd, &push, sizeof(push));
                        vkCmdDraw(cmd, 3, 1, 0, 0);
                        ++draws;
                    }
                }
                tx = end;
            }
        }
        stats_.light_tile_draws = draws;
        stats_.light_tile_work = static_cast<float>(work / (static_cast<double>(half_area.width) * half_area.height * entries.size()));
    };
    if (half_lights) {
        UseTargets(cmd, {{&normal_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                         {&material_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                         {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                         {&light_half_[0], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                         {&light_half_[1], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
        BeginPass(cmd, half_area, {{&light_half_[0], true, {}}, {&light_half_[1], true, {}}});
        CropToView(cmd, view, 2);
        static const bool tile_cull = std::getenv("PT_LIGHT_TILES") != nullptr && std::atoi(std::getenv("PT_LIGHT_TILES")) != 0;  // opt-in: only ~3% in the heavy hallway
        VkPipeline full_pipeline = light_all_half_;
        VkPipeline lean_pipeline = light_all_half_lean_;
        static const bool cull_lights = std::getenv("PT_LIGHT_CULL") == nullptr || std::atoi(std::getenv("PT_LIGHT_CULL")) != 0;
        const bool by_subgroup = toggles.light_subgroup && cull_lights && light_all_half_sg_ && light_all_half_lean_sg_;
        if (by_subgroup) {
            full_pipeline = light_all_half_sg_;
            lean_pipeline = light_all_half_lean_sg_;
        }
        if (view.index == main_view_.index) {
            stats_.light_subgroup = by_subgroup;
        }
        if (light_variant > 0 && light_variant <= static_cast<int>(light_half_variants_.size()) && light_half_variants_[light_variant - 1].first &&
            light_half_variants_[light_variant - 1].second) {
            full_pipeline = light_half_variants_[light_variant - 1].first;
            lean_pipeline = light_half_variants_[light_variant - 1].second;
        }
        if (tile_cull && view.index == main_view_.index) {
            draw_light_tiles(full_pipeline);
        } else {
            static const bool lean_lights = std::getenv("PT_LIGHT_LEAN") == nullptr || std::atoi(std::getenv("PT_LIGHT_LEAN")) != 0;
            draw_light_list(full_pipeline, lean_lights ? lean_pipeline : VK_NULL_HANDLE);
        }
        vkCmdEndRendering(cmd);
        UseTargets(cmd, {{&light_half_[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {&light_half_[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    }
    if (timed) {
        Stamp(cmd, 14);
    }
    UseTargets(cmd, {{&albedo_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&normal_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&material_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                     {&diffuse_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&specular_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, area, {{&diffuse_, true, {}}, {&specular_, true, {}}}, &depth_, true, false);
    CropToView(cmd, view, 1);
    if (half_lights) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, light_resolve_);
        gpu::PassPush push;
        push.ids = glm::uvec4(probes ? (quarter_probes ? 4u : 1u) : 3u, half_area.width, half_area.height, 1u);
        push.f0 = glm::vec4(40.0f, 8.0f, 0.0f, 0.0f);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDraw(cmd, 3, 1, 0, 0);
    } else if (probes) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, probe_resolve_);
        gpu::PassPush push;
        push.ids = glm::uvec4(legacy_resolve ? 2u : (shrink ? 1u : 0u), acc_area.width, acc_area.height, view.index);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }
    if (half_lights) {
        // the lights are in the resolve
    } else if (lights && light_count_ > 0 && single_pass) {
        draw_light_list(light_all_);
    } else if (lights && light_count_ > 0) {
        if (rt_active_ || contact) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rt_active_ ? light_rt_ : light_contact_);
            const VkDescriptorSet rt_set = rt_->Set(renderer_->FrameIndex());
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rt_->Layout(), 2, 1, &rt_set, 0, nullptr);
        } else {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, light_);
        }
        vkCmdSetCullMode(cmd, cull);
        for (uint32_t i = 0; i < light_count_; ++i) {
            const SceneLight& l = *light_sources_[i];
            if (const char* only = std::getenv("PT_LIGHT_DRAW_ONLY"); only && l.name.find(only) == std::string::npos) {
                continue;
            }
            if ((l.hidden_views & view.view_bit) != 0) {
                continue;
            }
            const float radius = l.outer_range * 1.02f + 0.05f;
            glm::mat4 volume = glm::translate(glm::mat4(1.0f), l.position) * glm::scale(glm::mat4(1.0f), glm::vec3(radius));
            if (l.has_area) {
                const glm::mat3 box(l.area_world);
                const glm::vec3 half(glm::length(box[0]), glm::length(box[1]), glm::length(box[2]));
                if (half.x * half.y * half.z < radius * radius * radius) {
                    volume = l.area_world;
                }
            }
            gpu::PassPush push;
            const uint32_t mirror_light = mirror_shadow_lights_[i];
            const bool has_shadow = view.view_bit == 2 ? mirror_light != gpu::kInvalid : (light_shadow_views_[i] & view.view_bit) != 0;
            const uint32_t light_index = view.view_bit == 2 && has_shadow ? mirror_light : i;
            push.ids = glm::uvec4(view.index, light_index, toggles.shadows && has_shadow ? 1u : 0u, 0);
            if (const char* unshadowed = std::getenv("PT_LIGHT_DRAW_NO_SHADOW"); unshadowed && l.name.find(unshadowed) != std::string::npos) {
                push.ids.z = 0;
            }
            push.f0.x = contact ? rt_contact_reach_ : 0.0f;
            push.f0.y = contact && rt_contact_legacy_ ? 1.0f : 0.0f;
            push.m = volume;
            PushConstants(cmd, &push, sizeof(push));
            vkCmdDraw(cmd, 36, 1, 0, 0);
        }
    }
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&diffuse_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {&specular_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
}

void SceneRenderer::RecordLuminance(VkCommandBuffer cmd) {
    FrameSlot& slot = slots_[renderer_->FrameIndex()];
    const uint32_t gx = (extent_.width + 31) / 32;
    const uint32_t gy = (extent_.height + 31) / 32;
    if (gx * gy > 16384) {
        return;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, luminance_);
    BindSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE);
    gpu::PassPush push;
    PushConstants(cmd, &push, sizeof(push));
    vkCmdDispatch(cmd, gx, gy, 1);
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
    slot.luminance_groups = gx * gy;
}

void SceneRenderer::UpdateReflectionTexture(const std::string& path) {
    if (path == reflection_key_ || !vfs_) {
        return;
    }
    reflection_key_ = path;
    reflection_cube_ = 0;
    if (path.empty()) {
        return;
    }
    bool ok = false;
    const uint32_t index = textures_->LoadFox(vfs_->Textures(), path, &ok);
    const uint32_t slot = ok ? textures_->CubeSlot(index) : TextureManager::kNoCube;
    reflection_cube_ = slot == TextureManager::kNoCube ? 0 : slot;
    LogInfo("scene renderer: reflection texture {} {}", path, slot == TextureManager::kNoCube ? "is not a loadable cube map" : "loaded");
}

uint32_t SceneRenderer::ForwardLights(const Draw& draw, glm::vec4 aux[2], uint8_t view_bit) const {
    const glm::vec3 local_center = (draw.mesh->bounds_min + draw.mesh->bounds_max) * 0.5f;
    const glm::vec3 local_half = (draw.mesh->bounds_max - draw.mesh->bounds_min) * 0.5f;
    const glm::mat3 m(draw.transform);
    const glm::vec3 half = glm::abs(m[0]) * local_half.x + glm::abs(m[1]) * local_half.y + glm::abs(m[2]) * local_half.z;
    const glm::vec3 center = glm::vec3(draw.transform * glm::vec4(local_center, 1.0f));
    const glm::vec3 area_point = local_center + glm::vec3(draw.transform[3]);
    OrientedBox model_box;
    model_box.center = area_point;
    model_box.half = local_half;
    for (int i = 0; i < 3; ++i) {
        const float len = glm::length(m[i]);
        model_box.axes[i] = len > 1.0e-12f ? m[i] / len : model_box.axes[i];
    }
    const float radius = std::max({half.x, half.y, half.z});
    struct Candidate {
        uint32_t index = 0;
        float score = 0.0f;
        float cone = 1.0f;
    };
    std::vector<Candidate> candidates;
    for (uint32_t i = 0; i < light_count_ && i < 0xFFu; ++i) {
        const SceneLight& l = *light_sources_[i];
        const LightBox& box = light_boxes_[i];
        if ((l.hidden_views & view_bit) != 0 || glm::any(glm::greaterThan(box.lo, center + half)) ||
            glm::any(glm::lessThan(box.hi, center - half))) {
            continue;
        }
        if (l.has_area) {
            if (!BoxesOverlap(model_box, BoxFromMatrix(l.area_world))) {
                continue;
            }
        }
        float cone = 1.0f;
        const float score = LightScore(l, center, radius, cone);
        candidates.push_back({i, score, cone});
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    uint32_t lights = 0xFFFFFFu;
    uint32_t cones = 0;
    for (uint32_t k = 0; k < 3 && k < candidates.size(); ++k) {
        lights = (lights & ~(0xFFu << (8 * k))) | (candidates[k].index << (8 * k));
        cones |= static_cast<uint32_t>(std::lround(candidates[k].cone * 1023.0f)) << (10 * k);
    }
    std::vector<const SceneProbe*> probes;
    for (const SceneProbe& p : lighting_->probes) {
        const glm::mat3 b(p.box_world);
        const glm::vec3 probe_half = glm::abs(b[0]) + glm::abs(b[1]) + glm::abs(b[2]);
        if (glm::all(glm::lessThanEqual(glm::abs(glm::vec3(p.box_world[3]) - center), probe_half + half))) {
            if (PointInBox(area_point, BoxFromMatrix(p.box_world))) {
                probes.push_back(&p);
            }
        }
    }
    std::stable_sort(probes.begin(), probes.end(), [](const SceneProbe* a, const SceneProbe* b) { return a->priority < b->priority; });
    float weights[3] = {0.0f, 0.0f, 0.0f};
    float left = 1.0f;
    float total = 0.0f;
    for (size_t k = 0; k < 3 && k < probes.size(); ++k) {
        const SceneProbe& p = *probes[k];
        const glm::vec3 q = glm::vec3(p.world_to_box * glm::vec4(center, 1.0f));
        const glm::vec3 f = glm::min(glm::clamp((1.0f - q) * p.positive_scale, 0.0f, 1.0f), glm::clamp((1.0f + q) * p.negative_scale, 0.0f, 1.0f));
        weights[k] = probes.size() == 1 ? 1.0f : left * p.weight * f.x * f.y * f.z;
        left -= weights[k];
        total += weights[k];
    }
    glm::vec3 sky(0.0f);
    glm::vec3 ground(0.0f);
    for (size_t k = 0; k < 3 && k < probes.size() && total >= 1.0e-5f; ++k) {
        const std::array<glm::vec3, 9>& sh = probes[k]->sh;
        sky += weights[k] / total * glm::max(sh[0] + sh[2] + 2.0f * sh[6], glm::vec3(0.0f));
        ground += weights[k] / total * glm::max(sh[0] - sh[2] + 2.0f * sh[6], glm::vec3(0.0f));
    }
    aux[0] = glm::vec4(0.5f * (sky - ground), std::bit_cast<float>(cones));
    aux[1] = glm::vec4(0.5f * (sky + ground), static_cast<float>(reflection_cube_));
    return lights;
}

void SceneRenderer::UpdateDominantLight(const Camera& camera, const SceneLighting& lighting, float dt) {
    const glm::vec3 p = camera.position + glm::vec3(0.0f, 0.0f, 2.0f);
    const glm::vec3 half = 0.9f * glm::abs(camera.Up()) + 0.25f * glm::abs(camera.Right());
    const glm::vec3 center = p + 0.25f * camera.Forward();
    const glm::vec3 lo = center - half;
    const glm::vec3 hi = center + half;
    const float radius = 0.5f * std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
    struct Candidate {
        const SceneLight* light = nullptr;
        float score = 0.0f;
        float strength = 0.0f;
    };
    std::vector<Candidate> candidates;
    for (const SceneLight& l : lighting.lights) {
        const LightBox box = LightGridBox(l);
        if (glm::any(glm::lessThan(box.hi, lo)) || glm::any(glm::greaterThan(box.lo, hi))) {
            continue;
        }
        float cone = 1.0f;
        const float score = LightScore(l, center, radius, cone);
        candidates.push_back({&l, score, glm::length(l.intensity) * cone / glm::pi<float>()});
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    float best = 0.0f;
    glm::vec3 found(0.0f, -1.0f, 0.0f);
    const SceneLight* chosen = nullptr;
    for (size_t k = 0; k < 4 && k < candidates.size(); ++k) {
        const glm::vec3 to = p - candidates[k].light->position;
        if (candidates[k].strength > best && glm::dot(to, to) > 0.0f) {
            best = candidates[k].strength;
            found = glm::normalize(to);
            chosen = candidates[k].light;
        }
    }
    dominant_.Step(found, dt);
    static const bool log = std::getenv("PT_DOMINANT_LOG") != nullptr;
    if (log) {
        LogInfo("dominant light: frame {} eye ({:.3f} {:.3f} {:.3f}) found ({:.3f} {:.3f} {:.3f}) from {} ({} candidates) out ({:.3f} {:.3f} {:.3f} {:.3f})",
                frame_counter_, camera.position.x, camera.position.y, camera.position.z, found.x, found.y, found.z,
                chosen ? (chosen->name.empty() ? std::string("(effect light)") : chosen->name) : std::string("none"), candidates.size(),
                dominant_.out.x, dominant_.out.y, dominant_.out.z, dominant_.out.w);
        for (size_t k = 0; k < 6 && k < candidates.size(); ++k) {
            const SceneLight& l = *candidates[k].light;
            LogInfo("dominant light:   {} {} at ({:.3f} {:.3f} {:.3f}) score {:.5f} strength {:.4f}", k, l.name.empty() ? std::string("(effect light)") : l.name,
                    l.position.x, l.position.y, l.position.z, candidates[k].score, candidates[k].strength);
        }
    }
}

uint32_t SceneRenderer::MirrorLights(const Draw& draw, glm::vec4 aux[2]) const {
    const uint32_t block = ForwardLights(draw, aux, 1u);
    for (uint32_t i = 0; i < light_count_ && i < 0xFFu; ++i) {
        const SceneLight& l = *light_sources_[i];
        if (l.id != kHandyLightId) {
            continue;
        }
        const glm::vec3 n = glm::normalize(-glm::vec3(draw.transform[2]));
        const glm::vec3 a = glm::normalize(l.direction);
        glm::vec3 hit(0.0f);
        const float na = glm::dot(n, a);
        if (std::abs(na) > 1.0e-5f) {
            hit = l.position + a * (glm::dot(n, glm::vec3(draw.transform[3]) - l.position) / na);
        }
        const glm::vec3 local = glm::clamp(glm::vec3(glm::inverse(draw.transform) * glm::vec4(hit, 1.0f)), draw.mesh->bounds_min, draw.mesh->bounds_max);
        const glm::vec3 to = glm::vec3(draw.transform * glm::vec4(local, 1.0f)) - l.position;
        const float dist = glm::length(to);
        const float cos_a = dist > 1.0e-6f ? glm::dot(a, to / dist) : 1.0f;
        const float cone = l.type == LightType::Spot ? std::pow(std::clamp((cos_a - l.cos_outer) * l.inv_cone_range, 0.0f, 1.0f), 2.7182817f) : 1.0f;
        aux[0].w = std::bit_cast<float>(static_cast<uint32_t>(std::lround(cone * 1023.0f)));
        return 0xFFFF00u | i;
    }
    return block;
}

void SceneRenderer::RecordForward(VkCommandBuffer cmd, const ViewSetup& view, RenderTarget& output) {
    const bool main_view = &output == &hdr_;
    bool any = false;
    for (const Draw& d : draws_) {
        const RenderPass pass = d.sub->pass;
        any = any || ((pass == RenderPass::Unlit || pass == RenderPass::Transparent) && d.sub->kind != gpu::kKindShadowOnly && Visible(d, view));
    }
    if (!any) {
        return;
    }
    if (main_view) {
        vkCmdEndRendering(cmd);
        UseTargets(cmd, {{&particles_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {&depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
        BeginPass(cmd, extent_, {{&particles_, true, {{0.0f, 0.0f, 0.0f, 1.0f}}}}, &depth_, false, false);
    }
    VkPipeline bound = VK_NULL_HANDLE;
    for (const Draw& d : draws_) {
        const RenderPass pass = d.sub->pass;
        if ((pass != RenderPass::Unlit && pass != RenderPass::Transparent) || d.sub->kind == gpu::kKindShadowOnly || !Visible(d, view)) {
            continue;
        }
        const bool emissive = d.sub->kind == gpu::kKindConstant || d.sub->kind == gpu::kKindSky;
        const VkPipeline pipeline = emissive ? forward_emissive_ : forward_;
        if (pipeline != bound) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            bound = pipeline;
        }
        uint32_t flags = main_view ? 0x80u : 0u;
        glm::vec4 aux[2]{};
        bool ask = false;
        if (d.sub->kind == gpu::kKindGlass) {
            flags |= ForwardLights(d, aux, view.view_bit) << 8;
        }
        if (d.sub->kind == gpu::kKindParallax) {
            bool is_mirror = mirror_stale_active_ && mirror_stale_.mesh == d.mesh && mirror_stale_.transform == d.transform;
            for (const SceneMirror* m : mirrors_) {
                is_mirror = is_mirror || (m->mesh == d.mesh && m->transform == d.transform);
            }
            if (is_mirror) {
                if (!main_view) {
                    continue;
                }
                flags |= 1u;
                FrameSlot& slot = slots_[renderer_->FrameIndex()];
                ask = slot.mirror_queries != VK_NULL_HANDLE && slot.mirror_asked < kMirrorQueries;
                if (ask) {
                    slot.mirror_from = {d.mesh, d.transform, view.eye, true};
                }
            }
            flags |= MirrorLights(d, aux) << 8;
            static const int mirror_dirt = [] {
                const char* value = std::getenv("PT_MIRROR_DIRT");
                return value ? std::atoi(value) : -1;
            }();
            if (mirror_dirt >= 0) {
                flags |= 2u;
                if (mirror_dirt > 0) {
                    flags |= 4u;
                }
            }
            static const bool raw_reflection = std::getenv("PT_MIRROR_RAW_REFLECTION") != nullptr;
            if (raw_reflection) {
                flags |= 8u;
            }
            static const bool linear_dirt = std::getenv("PT_MIRROR_LINEAR_DIRT") != nullptr;
            if (linear_dirt) {
                flags |= 16u;
            }
            static const bool trace_mirror_draw = std::getenv("PT_MIRROR_TRACE") != nullptr;
            static const bool trace_mirror_every = trace_mirror_draw && std::string_view(std::getenv("PT_MIRROR_TRACE")) == "every";
            if (trace_mirror_draw && (trace_mirror_every || frame_counter_ % 240 == 0) && is_mirror) {
                const uint32_t block = flags >> 8;
                LogInfo("mirror trace: draw mirror {} mesh {} flags {:#x} block {:#x} aux0 ({:.4f} {:.4f} {:.4f} {:#x}) aux1 ({:.4f} {:.4f} {:.4f} {:.4f})",
                        main_view ? "main" : "capture", d.mesh->name, flags, block, aux[0].x, aux[0].y, aux[0].z, std::bit_cast<uint32_t>(aux[0].w),
                        aux[1].x, aux[1].y, aux[1].z, aux[1].w);
            }
        }
        if (ask) {
            FrameSlot& slot = slots_[renderer_->FrameIndex()];
            vkCmdBeginQuery(cmd, slot.mirror_queries, slot.mirror_asked, 0);
            DrawMesh(cmd, d, view.index, flags, view.mirrored, false, aux);
            vkCmdEndQuery(cmd, slot.mirror_queries, slot.mirror_asked++);
            continue;
        }
        DrawMesh(cmd, d, view.index, flags, view.mirrored, false, aux);
    }
    if (!main_view) {
        return;
    }
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}, {&hdr_copy_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = copy.srcSubresource;
    copy.extent = {extent_.width, extent_.height, 1};
    vkCmdCopyImage(cmd, output.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_copy_.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &copy);
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&hdr_copy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&particles_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    BeginPass(cmd, extent_, {{&output, false, {}}});
    gpu::PassPush push;
    push.ids.x = 1u;
    Fullscreen(cmd, vfx_composite_, push);
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {&depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, extent_, {{&output, false, {}}}, &depth_, false, false);
}

void SceneRenderer::RecordEffects(VkCommandBuffer cmd, RenderTarget& output, SceneVfxContext context) {
    vkCmdEndRendering(cmd);
    // half resolution: the effects are drawn into half-size colour and depth targets (the depth is the nearest of each 2x2 block) and brought up
    // to full size, bilinearly, by vfx_composite_half.frag. Smoke is smooth and the overdraw of big soft quads is the cost.
    const bool half = toggles.vfx_half_res && particles_half_.Valid() && depth_half_.Valid() && vfx_depth_half_ && vfx_composite_half_;
    RenderTarget& target = half ? particles_half_ : particles_;
    RenderTarget& depth_target = half ? depth_half_ : depth_;
    const VkExtent2D target_extent = half ? particles_half_.Extent() : extent_;
    if (half) {
        UseTargets(cmd, {{&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}, {&depth_half_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
        BeginPass(cmd, target_extent, {}, &depth_half_, false, true);
        gpu::PassPush depth_push;
        Fullscreen(cmd, vfx_depth_half_, depth_push);
        vkCmdEndRendering(cmd);
        context.extent = target_extent;
        context.depth_view = depth_half_.image.view;
        context.half_res = true;
    }
    UseTargets(cmd, {{&target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {&depth_target, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
    BeginPass(cmd, target_extent, {{&target, true, {{0.0f, 0.0f, 0.0f, 1.0f}}}}, &depth_target, true, false);
    uint32_t recorded = 0;
    context.subset = kVfxOffscreen;
    context.recorded = &recorded;
    bool copied = false;
    context.copy_scene = nullptr;
    if (context.scene_copy_view) {
        context.copy_scene = [&] {
            if (copied) {
                return;
            }
            copied = true;
            vkCmdEndRendering(cmd);
            UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}, {&hdr_copy_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.dstSubresource = copy.srcSubresource;
            copy.extent = {extent_.width, extent_.height, 1};
            vkCmdCopyImage(cmd, output.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_copy_.image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            UseTargets(cmd, {{&hdr_copy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                             {&target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                             {&depth_target, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
            BeginPass(cmd, target_extent, {{&target, false, {}}}, &depth_target, true, false);
        };
    }
    vfx_forward(context);
    BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
    vkCmdEndRendering(cmd);
    if (recorded > 0) {
        UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}, {&hdr_copy_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = copy.srcSubresource;
        copy.extent = {extent_.width, extent_.height, 1};
        vkCmdCopyImage(cmd, output.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_copy_.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &copy);
        UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                         {&hdr_copy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                         {&target, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
        BeginPass(cmd, extent_, {{&output, false, {}}});
        gpu::PassPush push;
        Fullscreen(cmd, half ? vfx_composite_half_ : vfx_composite_, push);
        vkCmdEndRendering(cmd);
    }
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
    BeginPass(cmd, extent_, {{&output, false, {}}}, &depth_, true, false);
}

void SceneRenderer::RecordSceneCopy(VkCommandBuffer cmd, RenderTarget& output) {
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}, {&hdr_copy_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = copy.srcSubresource;
    copy.extent = {extent_.width, extent_.height, 1};
    vkCmdCopyImage(cmd, output.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_copy_.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &copy);
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&hdr_copy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
    BeginPass(cmd, extent_, {{&output, false, {}}}, &depth_, true, false);
}

void SceneRenderer::RecordMirrorTemporal(VkCommandBuffer cmd) {
    const uint32_t size = mirror_view_.area.width;
    const glm::vec3 origin(mirrors_.front()->transform[3]);
    const float capture_exposure = frame_->views[mirror_view_.index].exposure.x;
    const bool valid_history = mirror_history_valid_ && !up_.reset && mirror_history_size_ == size &&
                               glm::distance(origin, mirror_history_origin_) < 0.001f;
    UseTargets(cmd, {{&mirror_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                     {&mirror_history_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&mirror_temporal_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, mirror_view_.area, {{&mirror_temporal_, false, {}}});
    gpu::PassPush push;
    push.ids = glm::uvec4(valid_history ? 1u : 0u, 0, 0, mirror_view_.index);
    push.f0 = glm::vec4(size, size, 1.0f / extent_.width, 1.0f / extent_.height);
    push.f1 = glm::vec4(capture_exposure / std::max(mirror_history_exposure_, 1.0e-12f), 0.9f, 0.0f, 0.0f);
    push.m = mirror_previous_view_projection_;
    Fullscreen(cmd, mirror_temporal_pipeline_, push);
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&mirror_temporal_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
                     {&mirror_history_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL},
                     {&mirror_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = copy.srcSubresource;
    copy.extent = {size, size, 1};
    vkCmdCopyImage(cmd, mirror_temporal_.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mirror_history_.image.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    vkCmdCopyImage(cmd, mirror_temporal_.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mirror_.image.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    UseTargets(cmd, {{&mirror_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&mirror_history_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    mirror_previous_view_projection_ = mirror_current_view_projection_;
    mirror_history_exposure_ = capture_exposure;
    mirror_history_origin_ = origin;
    mirror_history_size_ = size;
    mirror_history_valid_ = true;
}

void SceneRenderer::RecordReflections(VkCommandBuffer cmd, const ViewSetup& view) {
    constexpr float kFarLimit = 2000.0f - 0.01f;
    constexpr float kLines = 1080.0f;
    const glm::mat3 rotation(frame_->views[view.index].view);
    const glm::vec3 plane = glm::normalize(rotation * glm::vec3(0.0f, 1.0f, 0.0f));
    glm::vec3 forward = camera_.Forward();
    forward.y = 0.0f;
    const float length = glm::length(forward);
    const glm::vec3 horizontal = length > 1.0e-6f ? rotation * (forward / length) : glm::vec3(0.0f);
    const float aspect = static_cast<float>(extent_.width) / static_cast<float>(std::max(extent_.height, 1u));

    UseTargets(cmd, {{&normal_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                     {&refmap_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    gpu::PassPush push;
    push.ids = glm::uvec4(view.index, 0, 0, 0);
    push.f0 = glm::vec4(plane, kFarLimit);
    static const bool depth_legacy = std::getenv("PT_REFLECT_DEPTH_LEGACY") != nullptr;
    static const bool shift_first = std::getenv("PT_REFLECT_MARCH_SHIFT_FIRST") != nullptr;
    push.f1 = glm::vec4(kLines * aspect, kLines, depth_legacy ? 1.0f : 0.0f, shift_first ? 1.0f : 0.0f);
    push.f2 = glm::vec4(1.0f / static_cast<float>(refmap_.Extent().width), 1.0f / static_cast<float>(refmap_.Extent().height), 0.0f, 0.0f);
    static const bool march_fixed = std::getenv("PT_REFLECT_MARCH_FIXED") != nullptr;
    static const bool temporal_off_march = std::getenv("PT_REFLECT_TEMPORAL_OFF") != nullptr;
    if (up_.enabled && !temporal_off_march && !march_fixed && reflect_layer_.Valid() && reflect_temporal_pipeline_ && reflect_layer_pipeline_) {
        push.f2.z = 1.0f;
        push.f2.w = static_cast<float>(frame_counter_ % 64u);
    }
    if (rt_reflections_) {
        UseTargets(cmd, {{&refmap_color_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
        BeginPass(cmd, refmap_.Extent(), {{&refmap_, false, {}}, {&refmap_color_, false, {}}});
        static const uint32_t debug = [] {
            const char* value = std::getenv("PT_RT_REFLECTION_DEBUG");
            return value ? (std::atoi(value) == 2 ? 2u : 1u) : 0u;
        }();
        push.ids = glm::uvec4(view.index, light_count_, probe_count_, debug);
        uint32_t hidden[16] = {};
        for (uint32_t i = 0; i < light_count_ && i < 256; ++i) {
            if ((light_sources_[i]->hidden_views & view.view_bit) != 0) {
                hidden[i >> 5] |= 1u << (i & 31u);
            }
        }
        std::memcpy(&push.m, hidden, sizeof(hidden));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, reflect_make_rt_);
        const VkDescriptorSet rt_set = rt_->Set(renderer_->FrameIndex());
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rt_->Layout(), 2, 1, &rt_set, 0, nullptr);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        UseTargets(cmd, {{&refmap_color_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
        push.ids = glm::uvec4(view.index, 0, 0, 0);
        push.m = glm::mat4(1.0f);
    } else {
        BeginPass(cmd, refmap_.Extent(), {{&refmap_, false, {}}});
        Fullscreen(cmd, reflect_make_, push);
        vkCmdEndRendering(cmd);
    }

    UseTargets(cmd, {{&refmap_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&hdr_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
                     {&hdr_copy_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = copy.srcSubresource;
    copy.extent = {extent_.width, extent_.height, 1};
    vkCmdCopyImage(cmd, hdr_.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_copy_.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &copy);
    push.f0 = glm::vec4(plane, depth_legacy ? 1.0f : 0.0f);
    const ScreenSettings& screen = lighting_->screen;
    push.f1 = glm::vec4(1.0f, 1.0f, screen.reflect_scale, screen.reflect_bias);
    push.f2 = glm::vec4(horizontal, screen.reflect_edge ? 1.0f : 0.0f);
    static const bool temporal_off = std::getenv("PT_REFLECT_TEMPORAL_OFF") != nullptr;
    if (up_.enabled && !temporal_off && reflect_layer_.Valid() && reflect_temporal_pipeline_ &&
        (rt_reflections_ ? reflect_layer_rt_ : reflect_layer_pipeline_)) {
        RecordReflectionTemporal(cmd, view, push);
        return;
    }
    reflect_history_valid_ = false;
    reflect_post_upscale_ = false;
    UseTargets(cmd, {{&hdr_copy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&material_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&hdr_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, extent_, {{&hdr_, false, {}}});
    if (rt_reflections_) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, reflect_blend_rt_);
        const VkDescriptorSet rt_set = rt_->Set(renderer_->FrameIndex());
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rt_->Layout(), 2, 1, &rt_set, 0, nullptr);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDraw(cmd, 3, 1, 0, 0);
    } else {
        Fullscreen(cmd, reflect_blend_, push);
    }
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&hdr_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
}

void SceneRenderer::RecordReflectionTemporal(VkCommandBuffer cmd, const ViewSetup& view, gpu::PassPush push) {
    const float exposure = frame_->views[view.index].exposure.x;
    const bool valid_history = reflect_history_valid_ && !up_.reset && reflect_history_frame_ + 1 == frame_counter_;
    static uint32_t logged = 0;
    if (logged < 3 || (frame_counter_ % 600) == 0) {
        ++logged;
        LogInfo("reflection temporal: frame {} history {} exposure {:.4g}", frame_counter_, valid_history ? 1 : 0, exposure);
    }
    const uint32_t previous = reflect_history_index_;
    const uint32_t current = 1u - previous;
    UseTargets(cmd, {{&hdr_copy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&material_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&reflect_layer_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&reflect_offset_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, extent_, {{&reflect_layer_, false, {}}, {&reflect_offset_, false, {}}});
    push.m = previous_view_projection_;
    if (rt_reflections_) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, reflect_layer_rt_);
        const VkDescriptorSet rt_set = rt_->Set(renderer_->FrameIndex());
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rt_->Layout(), 2, 1, &rt_set, 0, nullptr);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDraw(cmd, 3, 1, 0, 0);
    } else {
        Fullscreen(cmd, reflect_layer_pipeline_, push);
    }
    vkCmdEndRendering(cmd);

    UseTargets(cmd, {{&reflect_layer_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&reflect_offset_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&reflect_history_[previous], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&reflect_history_[current], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&hdr_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, extent_, {{&hdr_, false, {}}, {&reflect_history_[current], false, {}}});
    gpu::PassPush temporal;
    temporal.ids = glm::uvec4(view.index, valid_history ? 1u : 0u, gpu::kImgReflectHistoryA + previous, 0u);
    static const bool pre_upscale = std::getenv("PT_REFLECT_PRE_UPSCALE") != nullptr;
    reflect_post_upscale_ = !pre_upscale;
    temporal.f1 = glm::vec4(exposure / std::max(reflect_history_exposure_, 1.0e-12f), 0.9f, 1.25f, reflect_post_upscale_ ? 1.0f : 0.0f);
    Fullscreen(cmd, reflect_temporal_pipeline_, temporal);
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&hdr_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&reflect_history_[current], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    reflect_history_index_ = current;
    reflect_history_frame_ = frame_counter_;
    reflect_history_exposure_ = exposure;
    reflect_history_valid_ = true;
}

void SceneRenderer::Stamp(VkCommandBuffer cmd, uint32_t index) {
    if (queries_) {
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queries_, index);
    }
}

void SceneRenderer::RecordObjectVelocity(VkCommandBuffer cmd, const ViewSetup& view) {
    UseTargets(cmd, {{&object_velocity_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
    BeginPass(cmd, extent_, {{&object_velocity_, true, {}}}, &depth_, true, false);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, velocity_pipeline_);
    for (const Draw& d : draws_) {
        const SubMesh& sub = *d.sub;
        if (d.previous_model == gpu::kInvalid || sub.pass != RenderPass::Opaque || sub.kind != gpu::kKindDeferred || !Visible(d, view)) {
            continue;
        }
        vkCmdSetCullMode(cmd, sub.double_sided ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
        vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &d.mesh->vertices.buffer, &offset);
        vkCmdBindIndexBuffer(cmd, d.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        gpu::DrawPush push;
        push.model = d.transform;
        push.ids = glm::uvec4(view.index, d.material, motion_view_, sub.skinned ? d.skin_base : gpu::kInvalid);
        push.tint = d.tint;
        const uint32_t previous_skin = sub.skinned ? d.previous_skin : gpu::kInvalid;
        push.aux[0] = glm::vec4(std::bit_cast<float>(d.previous_model), std::bit_cast<float>(previous_skin), 0.0f, 0.0f);
        PushConstants(cmd, &push, sizeof(push));
        vkCmdDrawIndexed(cmd, sub.index_count, 1, sub.first_index, sub.vertex_offset, 0);
    }
    vkCmdEndRendering(cmd);
    UseTargets(cmd, {{&object_velocity_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
}

void SceneRenderer::RecordView(VkCommandBuffer cmd, const ViewSetup& view, RenderTarget& output, bool main_view) {
    BeginLabel(cmd, main_view ? "gbuffer" : "mirror gbuffer");
    RecordGBuffer(cmd, view);
    EndLabel(cmd);
    if (main_view) {
        Stamp(cmd, 3);
        if (MotionBlurActive() || taa_active_) {
            BeginLabel(cmd, "object velocity");
            RecordObjectVelocity(cmd, view);
            EndLabel(cmd);
        }
    }
    const bool occlusion = toggles.occlusion && lighting_->valid && main_view;
    if (occlusion) {
        BeginLabel(cmd, "occlusion");
        RecordOcclusion(cmd, view);
        EndLabel(cmd);
    }
    rt_ao_ready_ = false;
    if (main_view && rt_ao_active_ && lighting_->valid) {
        BeginLabel(cmd, "ray traced ambient occlusion");
        RecordRtAmbientOcclusion(cmd, view);
        EndLabel(cmd);
    }
    BeginLabel(cmd, main_view ? "lighting" : "mirror lighting");
    RecordLighting(cmd, view);
    EndLabel(cmd);
    static const bool sss_off = [] {
        const char* v = std::getenv("PT_SUBSURFACE");
        return v && v[0] == '0';
    }();
    if (main_view && sss_ready_ && !sss_off && lighting_->valid && lighting_->screen.subsurface_scatter && toggles.subsurface_scatter && sss_stale_) {
        sss_stale_ = !sss_.CreateTargets(extent_);  // left out by a render size change without a GPU wait (EnsureTargets)
    }
    if (main_view && sss_ready_ && !sss_off && !sss_stale_ && lighting_->valid && lighting_->screen.subsurface_scatter && toggles.subsurface_scatter) {
        sss_used_ = true;
        sss_last_frame_ = frame_counter_;
        BeginLabel(cmd, "subsurface scattering");
        sss_.Record(cmd, diffuse_, view.index, [&] { BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS); });
        EndLabel(cmd);
    }
    if (main_view) {
        Stamp(cmd, 4);
        BeginLabel(cmd, "luminance");
        RecordLuminance(cmd);
        EndLabel(cmd);
    }
    BeginLabel(cmd, main_view ? "compose and forward" : "mirror compose and forward");
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                     {&albedo_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                     {&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
    if (main_view && mirror_active_) {
        UseTargets(cmd, {{&mirror_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    }
    BeginPass(cmd, ViewArea(view), {{&output, false, {}}}, &depth_, true, false);
    CropToView(cmd, view, 1);
    gpu::PassPush push;
    push.ids = glm::uvec4(view.index, occlusion ? 1u : 0u, 0, 0);
    const TppAtmosphereSettings& tpp = lighting_->tpp;
    if (tpp.enabled && toggles.tpp_atmosphere) {
        push.ids.z = 1u;
        static const bool sky_off = [] {
            const char* s = std::getenv("PT_SKY");
            return s && std::string_view(s) == "0";
        }();
        if (tpp.sky && !sky_off) {
            push.ids.z |= 4u;
        }
    }
    if (tpp.tonemap && toggles.tpp_atmosphere) {
        push.ids.z |= 2u;
        const float t = std::clamp(tpp.threshold, 0.0f, 0.99f);
        const float u = std::max(tpp.range - t, 1.0e-3f);
        const float c = u * (1.0f - t) / std::max(t + u - 1.0f, 1.0e-3f);
        push.f0 = glm::vec4(1.0f / (c * c), t, c, 0.0f);
    }
    Fullscreen(cmd, compose_, push);
    vkCmdEndRendering(cmd);
    if (main_view && dump_requested_ && &output == &hdr_) {
        RecordDumpCopy(cmd, output, dump_compose_);
    }
    UseTargets(cmd, {{&depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL}});
    BeginPass(cmd, ViewArea(view), {{&output, false, {}}}, &depth_, false, false);
    CropToView(cmd, view, 1);
    RecordForward(cmd, view, output);
    vkCmdEndRendering(cmd);
    if (main_view && dump_requested_ && &output == &hdr_) {
        RecordDumpCopy(cmd, output, dump_forward_);
    }
    UseTargets(cmd, {{&depth_, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL}});
    if (main_view) {
        Stamp(cmd, 7);
    }
    BeginPass(cmd, ViewArea(view), {{&output, false, {}}}, &depth_, true, false);
    if (main_view && up_.enabled) {
        RecordOpaqueSnapshot(cmd, output);
    }
    if (vfx_forward) {
        SceneVfxContext context;
        context.cmd = cmd;
        context.view = view.view;
        context.projection = view.projection;
        context.view_projection = view.projection * view.view;
        context.eye = view.eye;
        context.extent = extent_;
        context.color_format = kHdrTargetFormat;
        context.depth_format = kDepthTargetFormat;
        context.depth_view = depth_.image.view;
        context.exposure = exposure_;
        context.frame_index = renderer_->FrameIndex();
        context.mirrored = view.mirrored || !main_view;
        if (lighting_->tpp.enabled && toggles.tpp_atmosphere) {
            std::copy(std::begin(frame_->fog), std::end(frame_->fog), std::begin(context.fog));
            context.fog_mode = 1u;
        }
        context.scene_copy_view = hdr_copy_.image.view;
        context.targets = target_generation_;
        if (&output == &hdr_) {
            context.copy_scene = [&] { RecordSceneCopy(cmd, output); };
            context.subset = kVfxScene;
        }
        vfx_forward(context);
        BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
        if (&output == &hdr_) {
            RecordEffects(cmd, output, context);
        }
    }
    vkCmdEndRendering(cmd);
    if (main_view && dump_requested_ && &output == &hdr_) {
        RecordDumpCopy(cmd, output, dump_scene_);
        dump_recorded_ = true;
    }
    UseTargets(cmd, {{&output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
    EndLabel(cmd);
    if (main_view) {
        Stamp(cmd, 5);
    }
}

void SceneRenderer::SettleExposure(const ExposureSettings& settings) {
    FrameSlot& slot = slots_[renderer_->FrameIndex()];
    renderer_->Context().Submit([&](VkCommandBuffer cmd) {
        BeginLabel(cmd, "settle exposure");
        BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
        RecordShadows(cmd);
        RecordGBuffer(cmd, main_view_);
        RecordLighting(cmd, main_view_);
        RecordLuminance(cmd);
        EndLabel(cmd);
    });
    vmaInvalidateAllocation(renderer_->Context().allocator, slot.luminance.allocation, 0, VK_WHOLE_SIZE);
    const glm::vec2* partial = static_cast<const glm::vec2*>(slot.luminance.mapped);
    double sum = 0.0;
    double count = 0.0;
    for (uint32_t i = 0; i < slot.luminance_groups; ++i) {
        sum += partial[i].x;
        count += partial[i].y;
    }
    adaptation_valid_ = true;
    if (count <= 0.0) {
        return;
    }
    const float raw = static_cast<float>(sum / count) / std::max(exposure_, 1.0e-12f);
    float ev = ev_;
    for (int i = 0; i < 64; ++i) {
        const float adapted = raw * std::exp2(ev);
        ev = std::clamp(ev + 0.5f * (std::log2(settings.key + 0.001f) - std::log2(adapted + 0.001f)), settings.min_ev, settings.max_ev);
    }
    ev_ = ev;
    exposure_ = ExposureFor(ev_, settings) * renderer_->exposure;
    for (uint32_t i = 0; i < view_count_; ++i) {
        frame_->views[i].exposure = glm::vec4(exposure_, 1.0f / std::max(exposure_, 1.0e-12f), ev_, frame_->views[i].exposure.w);
    }
    SetTppFog(lighting_->tpp);
    UploadFrame(slot);
    LogInfo("scene renderer: exposure settled at ev {:.2f} (luminance {:.4f}, exposure {:.5f}), {} lights, {} probes, {} shadow views, {} draws", ev_,
            raw, exposure_, light_count_, probe_count_, shadow_views_.size(), draws_.size());
}

void SceneRenderer::Render(const Camera& camera, const std::vector<DrawItem>& items) {
    Render(camera, items, fallback_, 1.0f / 60.0f);
}

void SceneRenderer::Render(const Camera& camera, const std::vector<DrawItem>& items, const SceneLighting& lighting, float dt) {
    const auto cpu_start = std::chrono::steady_clock::now();
    struct ToggleGuard {
        RenderToggles& toggles;
        RenderToggles saved;
        ~ToggleGuard() { toggles = saved; }
    } toggle_guard{toggles, toggles};
    if (vr_eye_ >= 0) {
        toggles.depth_of_field = false;
        toggles.motion_blur = false;
        toggles.film_grain = false;
        toggles.distortion = false;
        toggles.full_screen_blur = false;
    }
    if (frame_counter_ == 0) {
        ApplyEnvironmentOverrides();
    }
    if(!EnsureShadowTarget()) return;
    const VkExtent2D output = renderer_->RenderExtent();
    const bool upscaling = BeginUpscaleFrame(output);
    if (!EnsureTargets(upscaling ? up_.render : output, output, upscaling)) {
        return;
    }
    // after a render size change without a GPU wait: this slot's last frame is done (its fence was waited for in BeginFrame), so its sets
    // can take the new images now, and images retired three frames ago are unused
    if (const uint32_t bit = 1u << renderer_->FrameIndex(); (descriptor_dirty_slots_ & bit) != 0) {
        WriteImageDescriptors(bit);
        descriptor_dirty_slots_ &= ~bit;
    }
    FreeRetiredImages(false);
    FrameSlot& slot = slots_[renderer_->FrameIndex()];
    textures_->FlushMaterials();
    if (has_last_eye_ && glm::distance(camera.position, last_eye_) > kCameraCutDistance) {
        adaptation_valid_ = false;
    }
    last_eye_ = camera.position;
    has_last_eye_ = true;
    lighting_ = lighting.valid ? &lighting : &fallback_;
    UpdateColorLut(lighting_->screen);
    UpdateReflectionTexture(lighting_->reflection_texture);
    ReadMeasurements(slot, dt, lighting_->exposure);
    if (lighting_->exposure.pinned) {
        ev_ = lighting_->exposure.pinned_ev;
        adaptation_valid_ = true;
    } else if (ev_pinned_) {
        adaptation_valid_ = false;
    }
    ev_pinned_ = lighting_->exposure.pinned;
    if (!timing_ring_.empty()) {
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(renderer_->Context().allocator, budgets);
        const VkPhysicalDeviceMemoryProperties* memory = nullptr;
        vmaGetMemoryProperties(renderer_->Context().allocator, &memory);
        double bytes = 0.0;
        for (uint32_t h = 0; memory && h < memory->memoryHeapCount; ++h) {
            bytes += static_cast<double>(budgets[h].statistics.blockBytes);
        }
        stats_.device_mb = static_cast<float>(bytes / (1024.0 * 1024.0));
    }
    if (slot.timed && frame_counter_ > 8) {
        gpu_ms_sum_ += stats_.gpu_ms;
        ++gpu_samples_;
        if (!timing_ring_.empty()) {
            FrameTiming& t = timing_ring_[timing_count_++ % timing_ring_.size()];
            t.gpu_ms = stats_.gpu_ms;
            std::copy(std::begin(stats_.pass_ms), std::end(stats_.pass_ms), std::begin(t.pass_ms));
            std::copy(std::begin(stats_.part_ms), std::end(stats_.part_ms), std::begin(t.part_ms));
            t.device_mb = stats_.device_mb;
            t.frame = frame_counter_ >= Renderer::kFramesInFlight ? frame_counter_ - Renderer::kFramesInFlight : 0;
        }
    }
    ReadUpscaleTimestamps(slot);
    if (lighting_->valid && toggles.adaptation) {
        exposure_ = ExposureFor(ev_, lighting_->exposure) * renderer_->exposure;
    } else {
        exposure_ = renderer_->exposure;
    }
    UpdateMotion(camera, dt);
    rt_active_ = rt_ && raytracing.shadows && toggles.shadows;
    rt_reflections_ = rt_ && reflect_make_rt_ && raytracing.reflections && toggles.local_reflections;
    rt_contact_active_ = rt_ && light_contact_ && raytracing.contact_shadows && toggles.shadows;
    rt_ao_active_ = rt_ && rt_ao_trace_ && rt_ao_filter_ && probe_ao_ && raytracing.ambient_occlusion && toggles.probes && EnsureAoTargets();
    if (!rt_ao_active_) {
        rt_ao_history_ = false;
    }
    rt_ao_ready_ = false;
    UpdateDominantLight(camera, *lighting_, timed_ ? pending_time_ : dt);
    pending_time_ = 0.0f;
    ReadMirrorSight(slot);
    PrepareFrame(camera, items, *lighting_);
    SetTppFog(lighting_->tpp);
    UploadFrame(slot);
    if (!adaptation_valid_ && lighting_->valid && toggles.adaptation) {
        SettleExposure(lighting_->exposure);
    }
    VkCommandBuffer cmd = renderer_->Cmd();
    vkCmdResetQueryPool(cmd, slot.queries, 0, kTimestamps);
    if (slot.mirror_queries) {
        vkCmdResetQueryPool(cmd, slot.mirror_queries, 0, kMirrorQueries);
    }
    if (up_.enabled) {
        vkCmdResetQueryPool(cmd, slot.upscale_queries, 0, 4);
    }
    queries_ = slot.queries;
    Stamp(cmd, 0);
    BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
    BeginLabel(cmd, "shadows");
    RecordShadows(cmd);
    EndLabel(cmd);
    Stamp(cmd, 1);
    if (mirror_active_) {
        RecordView(cmd, mirror_view_, mirror_, false);
        if (mirror_temporal_enabled_) {
            RecordMirrorTemporal(cmd);
        } else {
            mirror_history_valid_ = false;
        }
        if (dump_requested_) {
            RecordDumpCopy(cmd, mirror_, dump_mirror_);
        }
        static const bool trace = std::getenv("PT_MIRROR_TRACE") != nullptr;
        if (trace) {
            uint32_t drawn = 0;
            for (const Draw& d : draws_) {
                drawn += Visible(d, mirror_view_) ? 1u : 0u;
            }
            LogInfo("mirror trace: capture view {} eye ({:.3f} {:.3f} {:.3f}) distance {:.3f} size {} draws {} of {}, lights {}, exposure {:.6f} "
                    "(main {:.6f} ev {:.3f})",
                    mirror_view_.index, mirror_view_.eye.x, mirror_view_.eye.y, mirror_view_.eye.z, mirror_view_.projection[3][2],
                    mirror_view_.area.width, drawn, draws_.size(), light_count_, frame_->views[mirror_view_.index].exposure.x, exposure_, ev_);
            static const bool probe_capture = [] {
                const char* value = std::getenv("PT_MIRROR_PROBE");
                return value && std::atoi(value) != 0;
            }();
            static vk::Buffer probe_buffers[3];
            if (probe_capture) {
                vk::Context& pctx = renderer_->Context();
                RenderTarget* targets[3] = {&albedo_, &material_, &diffuse_};
                const char* names[3] = {"albedo", "material", "diffuse"};
                const uint32_t side = mirror_view_.area.width;
                for (int t = 0; t < 3; ++t) {
                    RenderTarget& target = *targets[t];
                    if (!target.Valid()) {
                        continue;
                    }
                    const VkExtent3D e = target.image.extent;
                    const VkDeviceSize bytes = VkDeviceSize(e.width) * e.height * TargetTexelBytes(target.image.format);
                    if (probe_buffers[t].size < bytes) {
                        pctx.DestroyBuffer(probe_buffers[t]);
                        pctx.CreateBuffer(probe_buffers[t], bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
                    }
                    if (!probe_buffers[t].mapped) {
                        continue;
                    }
                    RecordDumpCopy(cmd, target, probe_buffers[t]);
                    pctx.Submit([&](VkCommandBuffer sync) { (void)sync; });
                    vmaInvalidateAllocation(pctx.allocator, probe_buffers[t].allocation, 0, VK_WHOLE_SIZE);
                    const bool wide = TargetTexelBytes(target.image.format) == 8;
                    double sum = 0.0;
                    float peak = 0.0f;
                    size_t lit = 0;
                    for (uint32_t y = 0; y < side; ++y) {
                        for (uint32_t x = 0; x < side; ++x) {
                            const size_t at = (size_t(y) * e.width + x) * 4;
                            float value = 0.0f;
                            if (wide) {
                                const uint16_t* half = static_cast<const uint16_t*>(probe_buffers[t].mapped);
                                for (uint32_t c = 0; c < 3; ++c) {
                                    value = std::max(value, HalfToFloat(half[at + c]));
                                }
                            } else {
                                const uint8_t* bytes8 = static_cast<const uint8_t*>(probe_buffers[t].mapped);
                                for (uint32_t c = 0; c < 3; ++c) {
                                    value = std::max(value, float(bytes8[at + c]) / 255.0f);
                                }
                            }
                            sum += value;
                            peak = std::max(peak, value);
                            lit += value > 1.0e-4f ? 1u : 0u;
                        }
                    }
                    const double mean = sum / (double(side) * side);
                    LogInfo("mirror trace: capture {} {}x{} mean {:.6f} peak {:.4f} lit {} of {} ({:.1f} %)", names[t], side, side, mean, peak, lit,
                            size_t(side) * side, 100.0 * double(lit) / (double(side) * side));
                }
            }
        }
    } else {
        mirror_history_valid_ = false;
    }
    Stamp(cmd, 2);
    RecordView(cmd, main_view_, hdr_, true);
    if (slot.mirror_queries && slot.mirror_asked == 0 && mirror_in_front_ && (mirror_active_ || mirror_stale_active_)) {
        // the level's occluders kept the whole mirror from being drawn: as hidden as behind a door
        const bool now = mirror_active_ && !mirrors_.empty();
        mirror_sight_ = {now ? mirrors_.front()->mesh : mirror_stale_.mesh, now ? mirrors_.front()->transform : mirror_stale_.transform, camera.position, false};
    }
    RecordReflectionSample(cmd, *lighting_);
    BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
    if (debug_view == DebugView::Lit || debug_view == DebugView::Ambient) {
        if (up_.enabled) {
            BeginLabel(cmd, "upscale inputs");
            RecordUpscaleInputs(cmd, main_view_);
            EndLabel(cmd);
        }
        Stamp(cmd, 8);
        reflect_post_upscale_ = false;
        if (toggles.local_reflections && lighting_->valid && lighting_->screen.local_reflections) {
            BeginLabel(cmd, "reflections");
            RecordReflections(cmd, main_view_);
            EndLabel(cmd);
        }
        Stamp(cmd, 9);
        if (up_.enabled) {
            BeginLabel(cmd, "upscale");
            RecordUpscale(cmd, dt);
            EndLabel(cmd);
            post_bindings_ = true;
            BindSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
        }
        Stamp(cmd, 10);
        BeginLabel(cmd, "post");
        RecordPost(cmd, *lighting_, dt);
        EndLabel(cmd);
        post_bindings_ = false;
    } else {
        for (uint32_t index : {8u, 9u, 10u, 11u}) {
            Stamp(cmd, index);
        }
        BeginLabel(cmd, "debug view");
        RecordDebug(cmd);
        EndLabel(cmd);
    }
    Stamp(cmd, 6);
    queries_ = VK_NULL_HANDLE;
    last_timed_slot_ = renderer_->FrameIndex();
    slot.timed = true;
    slot.measured = true;
    slot.exposure_used = exposure_;
    stats_.ev = ev_;
    stats_.exposure = exposure_;
    if (vr_eye_ != 1) {
        ++frame_counter_;
    }
    stats_.cpu_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - cpu_start).count();
    if (static const bool frame_csv = std::getenv("PT_FRAME_CSV") != nullptr; frame_csv) {
        const float interval = previous_frame_start_ == std::chrono::steady_clock::time_point{}
                                   ? 0.0f
                                   : std::chrono::duration<float, std::milli>(cpu_start - previous_frame_start_).count();
        frame_trace_.push_back({stats_.cpu_ms, interval, stats_.lights, stats_.shadow_views, stats_.draws});
    }
    previous_frame_start_ = cpu_start;
    if (frame_counter_ > 8) {
        cpu_ms_sum_ += stats_.cpu_ms;
        ++cpu_samples_;
    }
}

}
