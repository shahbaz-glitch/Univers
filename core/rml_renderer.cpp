#include <SDL3/SDL.h>

#include <RmlUi/Core.h>

#include <filament/Box.h>
#include <filament/Camera.h>
#include <filament/ColorGrading.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/Material.h>
#include <filament/MaterialInstance.h>
#include <filament/RenderTarget.h>
#include <filament/RenderableManager.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/Texture.h>
#include <filament/TextureSampler.h>
#include <filament/ToneMapper.h>
#include <filament/VertexBuffer.h>
#include <filament/View.h>
#include <filament/Viewport.h>
#include <math/mat4.h>
#include <math/vec2.h>
#include <math/vec4.h>
#include <utils/Entity.h>
#include <utils/EntityManager.h>

#include "api.h"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

struct RenderDiagService {
    uint32_t version = 1;
    const char* (*get_report)() = nullptr;
};

namespace {

static_assert(sizeof(Rml::Vertex) == 20, "Unexpected Rml::Vertex layout");
static_assert(offsetof(Rml::Vertex, position) == 0, "Unexpected Rml::Vertex::position offset");
static_assert(offsetof(Rml::Vertex, colour) == 8, "Unexpected Rml::Vertex::colour offset");
static_assert(offsetof(Rml::Vertex, tex_coord) == 12, "Unexpected Rml::Vertex::tex_coord offset");
static_assert(sizeof(int) == sizeof(uint32_t), "Expected 32-bit RmlUi index type");

constexpr uint32_t kMaxTextureDim          = 8192;
constexpr uint32_t kGradientLutWidth       = 256;
constexpr size_t kMaxBlendOrder            = 32767;
constexpr size_t kFrameRingSize            = 3;
constexpr uint64_t kResourceRetireFrames   = 5;
constexpr size_t kMaxFullResLayerTargets   = 16;
constexpr size_t kMaxHalfResLayerTargets   = 4;
constexpr uint32_t kIdleLayerReclaimFrames = 180;

struct RenderDiagFrame {
    int main_draws = 0;
    int main_solid = 0;
    int main_tex = 0;
    int main_grad = 0;
    int main_fx = 0;
    int passes = 0;
    int pool_size = 0;
    int pool_pinned = 0;
    int cap_hits = 0;
    int drop_clip = 0;
    int drop_pass = 0;
    int drop_geom = 0;
    int drop_tex = 0;
    int clear_main = 0;
    int cm_set = 0;
    int cm_inv = 0;
    int cm_int = 0;
    int cm_min_a = 255;
    int cm_max_a = 0;
    int cl_rep_while_cm = 0;
    int slt_calls = 0;
    int slt_draws = 0;
    int filter_blur = 0;
    int filter_mask = 0;
    int filter_ds = 0;
    int filter_cf = 0;
    bool had_bake = false;

    int pending_rg_s = 0;
    int pending_rg_t = 0;
    int pending_rg_g = 0;
    std::string trace;
};

struct RenderDiagGlobal {
    RenderDiagFrame cur{};
    RenderDiagFrame last{};
    int total_cap_hits = 0;
    int total_drop_clip = 0;
    int total_drop_pass = 0;
    int total_clear_main = 0;
    int total_cl_rep_while_cm = 0;
    int total_slt = 0;
    int peak_pool = 0;
    int peak_passes = 0;
    int global_cm_min_a = 255;
    int global_cm_max_a = 0;
    std::string last_bake_trace = "-";
};

RenderDiagGlobal g_rdiag;

void DiagAppendRaw(RenderDiagFrame& f, const char* token) {
    if (f.trace.size() >= 420) {
        return;
    }
    if (!f.trace.empty()) {
        f.trace.push_back(' ');
    }
    f.trace += token;
}

void DiagFlushRg(RenderDiagFrame& f) {
    if (f.pending_rg_s == 0 && f.pending_rg_t == 0 && f.pending_rg_g == 0) {
        return;
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), "RG(%d/%d/%d)", f.pending_rg_s, f.pending_rg_t, f.pending_rg_g);
    f.pending_rg_s = 0;
    f.pending_rg_t = 0;
    f.pending_rg_g = 0;
    DiagAppendRaw(f, buf);
}

void DiagToken(RenderDiagFrame& f, const char* token) {
    DiagFlushRg(f);
    DiagAppendRaw(f, token);
}

const char* GetRenderDiagReport() {
    static std::string out;
    const RenderDiagFrame& l = g_rdiag.last;
    char buf[2048];
    std::snprintf(
        buf, sizeof(buf),
        "D=%d(s%d t%d g%d fx%d) P=%d(pk%d) pool=%d(pk%d pin%d)\n"
        "ERR cap=%d/%d dClp=%d/%d dPas=%d/%d dG=%d dT=%d clrM=%d/%d\n"
        "CM S=%d I=%d X=%d a=[%d..%d](g%d..%d) repCM=%d/%d\n"
        "FLT B=%d M=%d DS=%d CF=%d | SLT=%d/%d sltD=%d\n"
        "LIVE: %s\n"
        "BAKE: %s",
        l.main_draws, l.main_solid, l.main_tex, l.main_grad, l.main_fx,
        l.passes, g_rdiag.peak_passes,
        l.pool_size, g_rdiag.peak_pool, l.pool_pinned,
        l.cap_hits, g_rdiag.total_cap_hits,
        l.drop_clip, g_rdiag.total_drop_clip,
        l.drop_pass, g_rdiag.total_drop_pass,
        l.drop_geom, l.drop_tex,
        l.clear_main, g_rdiag.total_clear_main,
        l.cm_set, l.cm_inv, l.cm_int,
        l.cm_min_a, l.cm_max_a, g_rdiag.global_cm_min_a, g_rdiag.global_cm_max_a,
        l.cl_rep_while_cm, g_rdiag.total_cl_rep_while_cm,
        l.filter_blur, l.filter_mask, l.filter_ds, l.filter_cf,
        l.slt_calls, g_rdiag.total_slt, l.slt_draws,
        l.trace.empty() ? "-" : l.trace.c_str(),
        g_rdiag.last_bake_trace.c_str());
    out = buf;
    return out.c_str();
}

RenderDiagService g_render_diag_service{1, &GetRenderDiagReport};

void FreeAllocatedBuffer(void* buffer, size_t, void*) {
    delete[] static_cast<uint8_t*>(buffer);
}

std::vector<uint8_t> ReadSdlAssetBytes(const char* path, bool log_missing = true) {
    SDL_IOStream* io = SDL_IOFromFile(path, "rb");
    if (io == nullptr) {
        if (log_missing) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: failed to open '%s': %s", path, SDL_GetError());
        }
        SDL_ClearError();
        return {};
    }

    const Sint64 size = SDL_GetIOSize(io);
    if (size <= 0) {
        SDL_CloseIO(io);
        return {};
    }

    std::vector<uint8_t> data(static_cast<size_t>(size));
    const size_t read_bytes = SDL_ReadIO(io, data.data(), data.size());
    SDL_CloseIO(io);

    if (read_bytes != data.size()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "RmlFilament: short read on '%s' (%zu/%zu bytes).",
                     path, read_bytes, data.size());
        return {};
    }
    return data;
}

std::vector<uint8_t> ReadRmlFileBytes(const Rml::String& source) {
    Rml::FileInterface* fi = Rml::GetFileInterface();
    if (fi == nullptr) {
        return {};
    }

    const Rml::FileHandle handle = fi->Open(source);
    if (handle == 0) {
        return {};
    }

    fi->Seek(handle, 0, SEEK_END);
    const size_t length = fi->Tell(handle);
    fi->Seek(handle, 0, SEEK_SET);

    std::vector<uint8_t> bytes(length);
    if (length > 0) {
        const size_t read_bytes = fi->Read(bytes.data(), length, handle);
        bytes.resize(read_bytes);
    }
    fi->Close(handle);
    return bytes;
}

filament::math::mat4f ToFilamentMat4(const Rml::Matrix4f* transform) {
    if (transform == nullptr) {
        return filament::math::mat4f();
    }
    const float* m = transform->data();
    return filament::math::mat4f(
        filament::math::float4(m[0],  m[1],  m[2],  m[3]),
        filament::math::float4(m[4],  m[5],  m[6],  m[7]),
        filament::math::float4(m[8],  m[9],  m[10], m[11]),
        filament::math::float4(m[12], m[13], m[14], m[15])
    );
}

filament::math::mat4f MakeRowMajorMat4(
    const filament::math::float4& r0,
    const filament::math::float4& r1,
    const filament::math::float4& r2,
    const filament::math::float4& r3) {
    return filament::math::mat4f(
        filament::math::float4(r0.x, r1.x, r2.x, r3.x),
        filament::math::float4(r0.y, r1.y, r2.y, r3.y),
        filament::math::float4(r0.z, r1.z, r2.z, r3.z),
        filament::math::float4(r0.w, r1.w, r2.w, r3.w)
    );
}

void BakeGradientLut(
    const Rml::ColorStopList& stops,
    bool repeating,
    float grad_length,
    float& out_first_stop,
    float& out_inv_span,
    std::array<uint8_t, kGradientLutWidth * 4>& out_rgba) {
    out_first_stop = 0.0f;
    out_inv_span = 1.0f;

    if (stops.empty()) {
        out_rgba.fill(0);
        return;
    }

    auto fill_solid = [&](Rml::ColourbPremultiplied c) {
        for (uint32_t i = 0; i < kGradientLutWidth; ++i) {
            out_rgba[i * 4 + 0] = c.red;
            out_rgba[i * 4 + 1] = c.green;
            out_rgba[i * 4 + 2] = c.blue;
            out_rgba[i * 4 + 3] = c.alpha;
        }
    };

    if (stops.size() == 1) {
        fill_solid(stops[0].color);
        return;
    }

    auto stop_pos = [grad_length](const Rml::ColorStop& s) -> float {
        if (s.position.unit == Rml::Unit::PX && grad_length > 1e-5f) {
            return s.position.number / grad_length;
        }
        return s.position.number;
    };

    auto to_byte = [](float v) -> Rml::byte {
        return static_cast<Rml::byte>(std::clamp<long>(std::lround(v), 0L, 255L));
    };

    const float first_pos = stop_pos(stops.front());
    const float last_pos  = stop_pos(stops.back());
    const float span      = last_pos - first_pos;

    float sample_min = 0.0f;
    float sample_max = 1.0f;
    if (repeating) {
        if (span <= 1e-5f) {
            fill_solid(stops.back().color);
            return;
        }
        out_first_stop = first_pos;
        out_inv_span   = 1.0f / span;
        sample_min     = first_pos;
        sample_max     = last_pos;
    }

    for (uint32_t i = 0; i < kGradientLutWidth; ++i) {
        const float frac = static_cast<float>(i) / static_cast<float>(kGradientLutWidth - 1);
        const float pos  = sample_min + frac * (sample_max - sample_min);

        Rml::ColourbPremultiplied c{};
        if (pos <= first_pos) {
            c = stops.front().color;
        } else if (pos >= last_pos) {
            c = stops.back().color;
        } else {
            size_t idx = 0;
            while (idx + 1 < stops.size() && stop_pos(stops[idx + 1]) < pos) {
                ++idx;
            }
            const auto& a = stops[idx];
            const auto& b = stops[std::min(idx + 1, stops.size() - 1)];
            const float pos_a = stop_pos(a);
            const float pos_b = stop_pos(b);
            const float seg   = pos_b - pos_a;
            const float f     = seg > 1e-6f ? std::clamp((pos - pos_a) / seg, 0.0f, 1.0f) : 1.0f;

            c.red   = to_byte(a.color.red   + (b.color.red   - a.color.red)   * f);
            c.green = to_byte(a.color.green + (b.color.green - a.color.green) * f);
            c.blue  = to_byte(a.color.blue  + (b.color.blue  - a.color.blue)  * f);
            c.alpha = to_byte(a.color.alpha + (b.color.alpha - a.color.alpha) * f);
        }

        out_rgba[i * 4 + 0] = c.red;
        out_rgba[i * 4 + 1] = c.green;
        out_rgba[i * 4 + 2] = c.blue;
        out_rgba[i * 4 + 3] = c.alpha;
    }
}

class FilamentRmlRenderInterface final : public Rml::RenderInterface {
public:
    struct CompiledGeometry {
        filament::VertexBuffer* vb = nullptr;
        filament::IndexBuffer* ib = nullptr;
        uint32_t index_count = 0;
        uint8_t min_alpha = 255;
        uint8_t max_alpha = 255;
    };

    enum class FilterKind {
        Blur,
        DropShadow,
        MaskImage,
        ColorFilter
    };

    struct CompiledFilter {
        FilterKind kind = FilterKind::ColorFilter;
        float sigma = 0.0f;
        Rml::Vector2f offset{0.0f, 0.0f};
        filament::math::float4 color_tint{1.0f, 1.0f, 1.0f, 1.0f};
        filament::math::mat4f color_matrix{};
        filament::math::float4 color_offset{0.0f, 0.0f, 0.0f, 0.0f};
        int mask_target_index = -1;
        filament::Texture* mask_texture = nullptr;
    };

    struct CompiledShader {
        filament::Texture* ramp_texture = nullptr;
        filament::math::float4 grad_geom{0.0f, 0.0f, 1.0f, 0.0f};
        filament::math::float4 grad_params{0.0f, 0.0f, 0.0f, 0.0f};
        filament::math::float4 stop_range{0.0f, 1.0f, 0.0f, 0.0f};
    };

    enum class DrawKind {
        UiGeometry,
        GradientGeometry,
        EffectQuad
    };

    struct DrawCommand {
        DrawKind kind = DrawKind::UiGeometry;

        CompiledGeometry* geometry = nullptr;
        filament::Texture* texture = nullptr;
        filament::math::mat4f transform{};
        Rml::Vector2f translation{0.0f, 0.0f};

        filament::math::float4 grad_geom{0.0f, 0.0f, 1.0f, 0.0f};
        filament::math::float4 grad_params{0.0f, 0.0f, 0.0f, 0.0f};
        filament::math::float4 stop_range{0.0f, 1.0f, 0.0f, 0.0f};

        filament::Texture* mask_texture = nullptr;
        filament::math::float4 rect{0.0f, 0.0f, 0.0f, 0.0f};
        filament::math::float4 uv_rect{0.0f, 1.0f, 1.0f, -1.0f};
        filament::math::float4 params0{0.0f, 0.0f, 0.0f, 1.0f};
        filament::math::float4 blur_dir{0.0f, 0.0f, 0.0f, 0.0f};
        filament::math::float4 uv_clamp{0.0f, 0.0f, 1.0f, 1.0f};
        filament::math::float4 color_tint{1.0f, 1.0f, 1.0f, 1.0f};
        filament::math::mat4f color_matrix{};
        filament::math::float4 color_offset{0.0f, 0.0f, 0.0f, 0.0f};

        bool scissor_enabled = false;
        Rml::Rectanglei scissor_region{};
    };

    struct TexturedMiSlot {
        filament::MaterialInstance* mi = nullptr;
        filament::Texture* bound_texture = nullptr;
    };

    struct EffectMiSlot {
        filament::MaterialInstance* mi = nullptr;
        filament::Texture* bound_source = nullptr;
        filament::Texture* bound_mask = nullptr;
    };

    struct LayerTarget {
        filament::Texture* texture = nullptr;
        filament::RenderTarget* render_target = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        int owner_refs = 0;
        bool pinned_until_main_view = false;
    };

    struct OffscreenPassNode {
        filament::Scene* scene = nullptr;
        filament::View* view = nullptr;
        filament::Camera* camera = nullptr;
        utils::Entity camera_entity{};
        utils::Entity renderable{};
        bool renderable_built = false;
        bool in_scene = false;
    };

    struct LayerRecord {
        Rml::LayerHandle handle = 0;
        int target_index = -1;
        std::vector<DrawCommand> pending_draws;
        bool flushed_once = false;
    };

    struct RetiredGeometry {
        CompiledGeometry* geom = nullptr;
        uint64_t destroy_after_frame = 0;
    };

    struct RetiredTexture {
        filament::Texture* tex = nullptr;
        uint64_t destroy_after_frame = 0;
    };

    struct RetiredRenderTarget {
        filament::RenderTarget* rt = nullptr;
        filament::Texture* attached_tex = nullptr;
        uint64_t destroy_after_frame = 0;
    };

    FilamentRmlRenderInterface(filament::Engine* engine, int width, int height)
        : m_engine(engine),
          m_width(std::max(1, width)),
          m_height(std::max(1, height)),
          m_sampler(filament::TextureSampler::MinFilter::LINEAR,
                    filament::TextureSampler::MagFilter::LINEAR,
                    filament::TextureSampler::WrapMode::CLAMP_TO_EDGE) {}

    ~FilamentRmlRenderInterface() override {
        Shutdown();
    }

    bool Init() {
        if (m_engine == nullptr) {
            return false;
        }

        m_material = LoadFirstMaterialAsset({
            "materials/rml_ui.filamat",
            "materials/Rml_ui.filamat"
        });
        if (m_material == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: failed to build rml_ui material.");
            Shutdown();
            return false;
        }

        m_effect_material = LoadFirstMaterialAsset({
            "materials/rml_effect.filamat",
            "materials/Rml_effect.filamat"
        });
        m_gradient_material = LoadFirstMaterialAsset({
            "materials/rml_gradient.filamat",
            "materials/Rml_gradient.filamat"
        });
        m_clear_skybox = filament::Skybox::Builder()
            .color({0.0f, 0.0f, 0.0f, 0.0f})
            .build(*m_engine);

        m_layers_supported = (m_effect_material != nullptr && m_clear_skybox != nullptr);

        m_white_texture = CreateTextureFromRGBA(kWhitePixel, 1, 1);
        if (m_white_texture == nullptr) {
            Shutdown();
            return false;
        }

        if (!CreateUnitQuad()) {
            Shutdown();
            return false;
        }

        filament::LinearToneMapper linear_tone_mapper;
        m_color_grading = filament::ColorGrading::Builder()
            .toneMapper(&linear_tone_mapper)
            .build(*m_engine);

        m_ui_scene = m_engine->createScene();
        m_ui_view  = m_engine->createView();
        m_ui_camera_entity = utils::EntityManager::get().create();
        m_ui_camera = !m_ui_camera_entity.isNull()
            ? m_engine->createCamera(m_ui_camera_entity)
            : nullptr;

        bool entities_ok = true;
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            m_ui_renderables[s] = utils::EntityManager::get().create();
            m_renderable_built[s] = false;
            m_active_pass_count[s] = 0;
            if (m_ui_renderables[s].isNull()) {
                entities_ok = false;
            }
        }

        if (m_ui_scene == nullptr || m_ui_view == nullptr ||
            m_ui_camera == nullptr || m_color_grading == nullptr || !entities_ok) {
            Shutdown();
            return false;
        }

        m_ui_view->setScene(m_ui_scene);
        m_ui_view->setCamera(m_ui_camera);
        m_ui_view->setBlendMode(filament::View::BlendMode::TRANSLUCENT);
        m_ui_view->setColorGrading(m_color_grading);
        m_ui_view->setPostProcessingEnabled(true);
        m_ui_view->setShadowingEnabled(false);
        m_ui_view->setFrustumCullingEnabled(false);
        m_ui_view->setScreenSpaceRefractionEnabled(false);
        m_ui_view->setAntiAliasing(filament::View::AntiAliasing::NONE);
        m_ui_view->setDithering(filament::View::Dithering::NONE);

        filament::View::MultiSampleAntiAliasingOptions msaa{};
        msaa.enabled = true;
        msaa.sampleCount = 4;
        msaa.customResolve = false;
        m_ui_view->setMultiSampleAntiAliasingOptions(msaa);

        Resize(m_width, m_height);
        return true;
    }

    void Shutdown() {
        if (m_engine == nullptr) {
            return;
        }

        DetachActiveRenderableFromScene();
        m_engine->flushAndWait();

        for (size_t s = 0; s < kFrameRingSize; ++s) {
            DestroyRenderableSlot(s);
            DestroyOffscreenPassNodes(s);
        }

        DestroyAllMaterialInstancePools();
        InvalidateMaskFilterReferences();
        DestroyAllLayerTargets();
        ForceFlushAllRetired();

        for (CompiledShader* shader : m_live_shaders) {
            delete shader;
        }
        m_live_shaders.clear();

        for (CompiledFilter* filter : m_live_filters) {
            delete filter;
        }
        m_live_filters.clear();

        for (CompiledGeometry* geom : m_live_geometries) {
            if (geom != nullptr) {
                if (geom->vb != nullptr) m_engine->destroy(geom->vb);
                if (geom->ib != nullptr) m_engine->destroy(geom->ib);
                delete geom;
            }
        }
        m_live_geometries.clear();

        for (filament::Texture* tex : m_live_textures) {
            if (tex != nullptr) {
                m_engine->destroy(tex);
            }
        }
        m_live_textures.clear();
        m_saved_textures.clear();

        if (m_unit_quad.vb != nullptr) {
            m_engine->destroy(m_unit_quad.vb);
            m_unit_quad.vb = nullptr;
        }
        if (m_unit_quad.ib != nullptr) {
            m_engine->destroy(m_unit_quad.ib);
            m_unit_quad.ib = nullptr;
        }
        m_unit_quad.index_count = 0;

        if (m_white_texture != nullptr) {
            m_engine->destroy(m_white_texture);
            m_white_texture = nullptr;
        }
        if (m_clear_skybox != nullptr) {
            m_engine->destroy(m_clear_skybox);
            m_clear_skybox = nullptr;
        }
        if (m_gradient_material != nullptr) {
            m_engine->destroy(m_gradient_material);
            m_gradient_material = nullptr;
        }
        if (m_effect_material != nullptr) {
            m_engine->destroy(m_effect_material);
            m_effect_material = nullptr;
        }
        if (m_material != nullptr) {
            m_engine->destroy(m_material);
            m_material = nullptr;
        }

        for (size_t s = 0; s < kFrameRingSize; ++s) {
            if (!m_ui_renderables[s].isNull()) {
                utils::EntityManager::get().destroy(m_ui_renderables[s]);
                m_ui_renderables[s] = {};
            }
        }

        if (m_ui_view != nullptr) {
            m_engine->destroy(m_ui_view);
            m_ui_view = nullptr;
        }
        if (m_color_grading != nullptr) {
            m_engine->destroy(m_color_grading);
            m_color_grading = nullptr;
        }
        if (m_ui_camera != nullptr) {
            m_engine->destroyCameraComponent(m_ui_camera_entity);
            m_ui_camera = nullptr;
        }
        if (!m_ui_camera_entity.isNull()) {
            utils::EntityManager::get().destroy(m_ui_camera_entity);
            m_ui_camera_entity = {};
        }
        if (m_ui_scene != nullptr) {
            m_engine->destroy(m_ui_scene);
            m_ui_scene = nullptr;
        }

        m_main_draws.clear();
        m_clip_content_draws.clear();
        m_layer_records.clear();
        m_layer_stack.clear();
        m_clip_mask_enabled = false;
        m_clip_mask_inverted = false;
        m_clip_mask_target_idx = -1;
        m_clip_mask_layer = 0;
        m_layers_supported = false;
        m_engine = nullptr;
    }

    void TrimMemory() {
        if (m_engine == nullptr) {
            return;
        }

        DetachActiveRenderableFromScene();
        m_engine->flushAndWait();

        for (size_t s = 0; s < kFrameRingSize; ++s) {
            DestroyRenderableSlot(s);
            DestroyOffscreenPassNodes(s);
        }

        DestroyAllMaterialInstancePools();
        InvalidateMaskFilterReferences();
        DestroyAllLayerTargets();
        ForceFlushAllRetired();

        m_main_draws.clear();
        m_main_draws.shrink_to_fit();
        m_clip_content_draws.clear();
        m_clip_content_draws.shrink_to_fit();
        m_idle_layer_frames = 0;
    }

    void Resize(int width, int height) {
        const int new_w = std::max(1, width);
        const int new_h = std::max(1, height);
        const bool size_changed = (new_w != m_width || new_h != m_height);

        m_width = new_w;
        m_height = new_h;

        if (size_changed && m_engine != nullptr && !m_layer_pool.empty()) {
            DetachActiveRenderableFromScene();
            m_engine->flushAndWait();
            for (size_t s = 0; s < kFrameRingSize; ++s) {
                DestroyRenderableSlot(s);
                ClearOffscreenPassRenderables(s);
                DestroyEffectPool(s);
            }
            InvalidateMaskFilterReferences();
            DestroyAllLayerTargets();
            m_idle_layer_frames = 0;
        }

        if (m_ui_view != nullptr) {
            m_ui_view->setViewport({
                0, 0, static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height)
            });
        }
        if (m_ui_camera != nullptr) {
            m_ui_camera->setProjection(
                filament::Camera::Projection::ORTHO,
                0.0, static_cast<double>(m_width),
                static_cast<double>(m_height), 0.0,
                -10000.0, 10000.0);
        }
    }

    void PrepareFrame(Rml::Context* ctx) {
        if (m_engine == nullptr || ctx == nullptr) {
            return;
        }

        DetachActiveRenderableFromScene();

        if (m_rendered_since_prep) {
            ++m_frame_counter;
            m_frame_slot = (m_frame_slot + 1) % kFrameRingSize;
            m_rendered_since_prep = false;
        }

        DestroyRenderableSlot(m_frame_slot);
        ClearOffscreenPassRenderables(m_frame_slot);
        RetireStaleMaterialInstances(m_frame_slot);
        FlushReadyRetiredResources();

        for (LayerTarget& lt : m_layer_pool) {
            lt.pinned_until_main_view = false;
        }

        if (!m_used_layers_this_frame && !m_layer_pool.empty()) {
            if (++m_idle_layer_frames >= kIdleLayerReclaimFrames) {
                TryReclaimIdleLayerTargets();
            }
        } else {
            m_idle_layer_frames = 0;
        }
        m_used_layers_this_frame = false;

        m_main_draws.clear();
        m_clip_content_draws.clear();
        m_clip_content_layer = 0;
        m_clip_mask_enabled = false;
        m_clip_mask_inverted = false;
        m_clip_mask_target_idx = -1;
        m_clip_mask_layer = 0;

        m_layer_records.clear();
        m_layer_stack.clear();
        m_layer_stack.push_back(0);
        m_next_layer_handle = 1;

        m_solid_used_in_slot = 0;
        m_textured_used_in_slot = 0;
        m_gradient_used_in_slot = 0;
        m_effect_used_in_slot = 0;
        m_active_pass_count[m_frame_slot] = 0;

        m_scissor_enabled = false;
        m_scissor_region = {};
        m_current_transform = filament::math::mat4f();

        g_rdiag.cur = RenderDiagFrame{};

        ctx->Update();
        ctx->Render();

        FlushPendingClipContent();
        if (m_clip_mask_target_idx >= 0) {
            ReleaseTargetRef(m_clip_mask_target_idx);
            m_clip_mask_target_idx = -1;
        }
        m_clip_mask_enabled = false;
        m_clip_mask_inverted = false;
        m_clip_mask_layer = 0;

        for (LayerRecord& rec : m_layer_records) {
            if (rec.target_index >= 0) {
                ReleaseTargetRef(rec.target_index);
                rec.target_index = -1;
            }
        }
        m_layer_records.clear();
        m_layer_stack.clear();

        BuildMainRenderable();

        if (m_renderable_built[m_frame_slot] || m_active_pass_count[m_frame_slot] > 0) {
            m_in_scene_slot = static_cast<int>(m_frame_slot);
        }

        // Snapshot frame diagnostics
        DiagFlushRg(g_rdiag.cur);
        g_rdiag.cur.main_draws = static_cast<int>(m_main_draws.size());
        for (const DrawCommand& c : m_main_draws) {
            if (c.kind == DrawKind::EffectQuad) ++g_rdiag.cur.main_fx;
            else if (c.kind == DrawKind::GradientGeometry) ++g_rdiag.cur.main_grad;
            else if (c.texture != nullptr) ++g_rdiag.cur.main_tex;
            else ++g_rdiag.cur.main_solid;
        }
        g_rdiag.cur.passes = static_cast<int>(m_active_pass_count[m_frame_slot]);
        g_rdiag.cur.pool_size = static_cast<int>(m_layer_pool.size());
        int pinned = 0;
        for (const LayerTarget& lt : m_layer_pool) {
            if (lt.pinned_until_main_view) ++pinned;
        }
        g_rdiag.cur.pool_pinned = pinned;

        g_rdiag.peak_pool = std::max(g_rdiag.peak_pool, g_rdiag.cur.pool_size);
        g_rdiag.peak_passes = std::max(g_rdiag.peak_passes, g_rdiag.cur.passes);

        if (g_rdiag.cur.had_bake) {
            g_rdiag.last_bake_trace = g_rdiag.cur.trace;
        }
        g_rdiag.last = g_rdiag.cur;
    }

    void Render(filament::Renderer* renderer) {
        m_rendered_since_prep = true;
        if (renderer == nullptr || m_in_scene_slot < 0) {
            return;
        }

        const size_t slot = static_cast<size_t>(m_in_scene_slot);
        const size_t pass_count = m_active_pass_count[slot];
        for (size_t i = 0; i < pass_count; ++i) {
            OffscreenPassNode& node = m_pass_nodes[slot][i];
            if (node.view != nullptr && node.in_scene) {
                renderer->render(node.view);
            }
        }

        if (m_ui_view != nullptr && m_renderable_built[slot]) {
            renderer->render(m_ui_view);
        }
    }

    Rml::CompiledGeometryHandle CompileGeometry(
        Rml::Span<const Rml::Vertex> vertices,
        Rml::Span<const int> indices) override {
        if (m_engine == nullptr || vertices.empty() || indices.empty()) {
            return 0;
        }

        constexpr size_t kMaxUint32 = std::numeric_limits<uint32_t>::max();
        if (vertices.size() > kMaxUint32 ||
            indices.size() > kMaxUint32 ||
            vertices.size() > (std::numeric_limits<size_t>::max() / sizeof(Rml::Vertex)) ||
            indices.size() > (std::numeric_limits<size_t>::max() / sizeof(uint32_t))) {
            return 0;
        }

        const size_t vb_bytes = vertices.size() * sizeof(Rml::Vertex);
        const size_t ib_bytes = indices.size() * sizeof(uint32_t);
        auto* vb_copy = new (std::nothrow) uint8_t[vb_bytes];
        auto* ib_copy = new (std::nothrow) uint8_t[ib_bytes];
        if (vb_copy == nullptr || ib_copy == nullptr) {
            delete[] vb_copy;
            delete[] ib_copy;
            return 0;
        }

        const uint32_t vertex_count = static_cast<uint32_t>(vertices.size());
        const uint32_t index_count  = static_cast<uint32_t>(indices.size());

        filament::VertexBuffer* vb = filament::VertexBuffer::Builder()
            .vertexCount(vertex_count)
            .bufferCount(1)
            .attribute(filament::VertexAttribute::POSITION, 0,
                       filament::VertexBuffer::AttributeType::FLOAT2,
                       offsetof(Rml::Vertex, position), sizeof(Rml::Vertex))
            .attribute(filament::VertexAttribute::COLOR, 0,
                       filament::VertexBuffer::AttributeType::UBYTE4,
                       offsetof(Rml::Vertex, colour), sizeof(Rml::Vertex))
            .normalized(filament::VertexAttribute::COLOR)
            .attribute(filament::VertexAttribute::UV0, 0,
                       filament::VertexBuffer::AttributeType::FLOAT2,
                       offsetof(Rml::Vertex, tex_coord), sizeof(Rml::Vertex))
            .build(*m_engine);

        filament::IndexBuffer* ib = filament::IndexBuffer::Builder()
            .indexCount(index_count)
            .bufferType(filament::IndexBuffer::IndexType::UINT)
            .build(*m_engine);

        if (vb == nullptr || ib == nullptr) {
            delete[] vb_copy;
            delete[] ib_copy;
            if (vb != nullptr) m_engine->destroy(vb);
            if (ib != nullptr) m_engine->destroy(ib);
            return 0;
        }

        std::memcpy(vb_copy, vertices.data(), vb_bytes);
        vb->setBufferAt(*m_engine, 0,
                        filament::VertexBuffer::BufferDescriptor(
                            vb_copy, vb_bytes, FreeAllocatedBuffer));

        std::memcpy(ib_copy, indices.data(), ib_bytes);
        ib->setBuffer(*m_engine,
                      filament::IndexBuffer::BufferDescriptor(
                          ib_copy, ib_bytes, FreeAllocatedBuffer));

        uint8_t min_a = 255;
        uint8_t max_a = 0;
        for (const Rml::Vertex& v : vertices) {
            min_a = std::min(min_a, v.colour.alpha);
            max_a = std::max(max_a, v.colour.alpha);
        }

        auto* geom = new (std::nothrow) CompiledGeometry{vb, ib, index_count, min_a, max_a};
        if (geom == nullptr) {
            m_engine->destroy(vb);
            m_engine->destroy(ib);
            return 0;
        }

        m_live_geometries.insert(geom);
        return reinterpret_cast<Rml::CompiledGeometryHandle>(geom);
    }

    void RenderGeometry(
        Rml::CompiledGeometryHandle geometry,
        Rml::Vector2f translation,
        Rml::TextureHandle texture) override {
        if (geometry == 0) {
            return;
        }

        auto* geom = reinterpret_cast<CompiledGeometry*>(geometry);
        if (m_live_geometries.find(geom) == m_live_geometries.end()) {
            ++g_rdiag.cur.drop_geom;
            return;
        }

        filament::Texture* tex = nullptr;
        if (texture != 0) {
            auto* candidate = reinterpret_cast<filament::Texture*>(texture);
            if (m_live_textures.find(candidate) == m_live_textures.end()) {
                ++g_rdiag.cur.drop_tex;
                return;
            }
            tex = candidate;
            if (m_saved_textures.find(tex) != m_saved_textures.end()) {
                ++g_rdiag.cur.slt_draws;
            }
        }

        if (IsScissorEmpty()) {
            return;
        }

        if (tex != nullptr) {
            ++g_rdiag.cur.pending_rg_t;
        } else {
            ++g_rdiag.cur.pending_rg_s;
        }

        DrawCommand cmd{};
        cmd.kind = DrawKind::UiGeometry;
        cmd.geometry = geom;
        cmd.texture = tex;
        cmd.transform = m_current_transform;
        cmd.translation = translation;
        cmd.scissor_enabled = m_scissor_enabled;
        cmd.scissor_region = m_scissor_region;

        PushDrawToActiveLayer(cmd);
    }

    void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override {
        if (geometry == 0) {
            return;
        }
        auto* geom = reinterpret_cast<CompiledGeometry*>(geometry);
        if (m_live_geometries.erase(geom) > 0) {
            m_retired_geometries.push_back(
                RetiredGeometry{geom, m_frame_counter + kResourceRetireFrames});
        }
    }

    Rml::TextureHandle LoadTexture(
        Rml::Vector2i& texture_dimensions,
        const Rml::String& source) override {
        if (m_engine == nullptr) {
            return 0;
        }

        const std::vector<uint8_t> encoded = ReadRmlFileBytes(source);
        if (encoded.empty() ||
            encoded.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return 0;
        }

        int w = 0, h = 0, channels = 0;
        stbi_uc* pixels = stbi_load_from_memory(
            encoded.data(), static_cast<int>(encoded.size()),
            &w, &h, &channels, 4);

        if (pixels == nullptr || w <= 0 || h <= 0 ||
            static_cast<uint32_t>(w) > kMaxTextureDim ||
            static_cast<uint32_t>(h) > kMaxTextureDim) {
            if (pixels != nullptr) {
                stbi_image_free(pixels);
            }
            return 0;
        }

        const size_t pixel_count = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < pixel_count; ++i) {
            uint8_t* p = pixels + i * 4;
            const uint32_t a = p[3];
            if (a < 255u) {
                p[0] = static_cast<uint8_t>((static_cast<uint32_t>(p[0]) * a + 127u) / 255u);
                p[1] = static_cast<uint8_t>((static_cast<uint32_t>(p[1]) * a + 127u) / 255u);
                p[2] = static_cast<uint8_t>((static_cast<uint32_t>(p[2]) * a + 127u) / 255u);
            }
        }

        texture_dimensions = {w, h};
        filament::Texture* tex = CreateTextureFromRGBA(
            pixels, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
        stbi_image_free(pixels);

        if (tex == nullptr) {
            return 0;
        }
        m_live_textures.insert(tex);
        return reinterpret_cast<Rml::TextureHandle>(tex);
    }

    Rml::TextureHandle GenerateTexture(
        Rml::Span<const Rml::byte> source,
        Rml::Vector2i source_dimensions) override {
        if (m_engine == nullptr ||
            source_dimensions.x <= 0 || source_dimensions.y <= 0 ||
            static_cast<uint32_t>(source_dimensions.x) > kMaxTextureDim ||
            static_cast<uint32_t>(source_dimensions.y) > kMaxTextureDim ||
            source.empty()) {
            return 0;
        }

        const size_t expected_bytes =
            static_cast<size_t>(source_dimensions.x) *
            static_cast<size_t>(source_dimensions.y) * 4u;
        if (source.size() < expected_bytes) {
            return 0;
        }

        filament::Texture* tex = CreateTextureFromRGBA(
            source.data(),
            static_cast<uint32_t>(source_dimensions.x),
            static_cast<uint32_t>(source_dimensions.y));
        if (tex == nullptr) {
            return 0;
        }

        m_live_textures.insert(tex);
        return reinterpret_cast<Rml::TextureHandle>(tex);
    }

    void ReleaseTexture(Rml::TextureHandle texture) override {
        if (texture == 0) {
            return;
        }
        auto* tex = reinterpret_cast<filament::Texture*>(texture);
        m_saved_textures.erase(tex);
        if (m_live_textures.erase(tex) > 0) {
            m_retired_textures.push_back(
                RetiredTexture{tex, m_frame_counter + kResourceRetireFrames});
        }
    }

    void EnableScissorRegion(bool enable) override {
        m_scissor_enabled = enable;
    }

    void SetScissorRegion(Rml::Rectanglei region) override {
        m_scissor_region = region;
    }

    void SetTransform(const Rml::Matrix4f* transform) override {
        m_current_transform = ToFilamentMat4(transform);
    }

    void EnableClipMask(bool enable) override {
        if (!m_layers_supported || m_engine == nullptr) {
            return;
        }
        if (enable == m_clip_mask_enabled) {
            return;
        }
        char buf[24];
        std::snprintf(buf, sizeof(buf), "ECM(%d@%d)", enable ? 1 : 0, static_cast<int>(CurrentLayerHandle()));
        DiagToken(g_rdiag.cur, buf);
        if (!enable) {
            FlushPendingClipContent();
        }
        m_clip_mask_enabled = enable;
    }

    void RenderToClipMask(
        Rml::ClipMaskOperation operation,
        Rml::CompiledGeometryHandle geometry,
        Rml::Vector2f translation) override {
        if (!m_layers_supported || m_engine == nullptr || geometry == 0) {
            return;
        }

        auto* geom = reinterpret_cast<CompiledGeometry*>(geometry);
        if (m_live_geometries.find(geom) == m_live_geometries.end()) {
            return;
        }

        const char* op_tag = "S";
        if (operation == Rml::ClipMaskOperation::Set) {
            ++g_rdiag.cur.cm_set;
            op_tag = "S";
        } else if (operation == Rml::ClipMaskOperation::SetInverse) {
            ++g_rdiag.cur.cm_inv;
            op_tag = "I";
        } else {
            ++g_rdiag.cur.cm_int;
            op_tag = "X";
        }

        g_rdiag.cur.cm_min_a = std::min<int>(g_rdiag.cur.cm_min_a, geom->min_alpha);
        g_rdiag.cur.cm_max_a = std::max<int>(g_rdiag.cur.cm_max_a, geom->max_alpha);
        g_rdiag.global_cm_min_a = std::min<int>(g_rdiag.global_cm_min_a, geom->min_alpha);
        g_rdiag.global_cm_max_a = std::max<int>(g_rdiag.global_cm_max_a, geom->max_alpha);

        char buf[40];
        std::snprintf(buf, sizeof(buf), "CM(%s,a%u,l%d)", op_tag, geom->min_alpha, static_cast<int>(CurrentLayerHandle()));
        DiagToken(g_rdiag.cur, buf);

        FlushPendingClipContent();

        DrawCommand geom_cmd{};
        geom_cmd.kind = DrawKind::UiGeometry;
        geom_cmd.geometry = geom;
        geom_cmd.texture = nullptr;
        geom_cmd.transform = m_current_transform;
        geom_cmd.translation = translation;
        geom_cmd.scissor_enabled = m_scissor_enabled;
        geom_cmd.scissor_region = m_scissor_region;

        const uint32_t uw = static_cast<uint32_t>(m_width);
        const uint32_t uh = static_cast<uint32_t>(m_height);
        const Rml::LayerHandle owner_layer = CurrentLayerHandle();

        if (operation == Rml::ClipMaskOperation::Set ||
            operation == Rml::ClipMaskOperation::SetInverse ||
            m_clip_mask_target_idx < 0) {
            const int new_mask_idx = AcquireLayerTarget(uw, uh);
            if (new_mask_idx < 0) {
                ++g_rdiag.cur.drop_clip;
                ++g_rdiag.total_drop_clip;
                return;
            }
            std::vector<DrawCommand> draws;
            draws.push_back(geom_cmd);
            if (!EmitOffscreenPass(
                    m_layer_pool[static_cast<size_t>(new_mask_idx)].render_target,
                    m_width, m_height, draws)) {
                ReleaseTargetRef(new_mask_idx);
                return;
            }
            if (m_clip_mask_target_idx >= 0) {
                ReleaseTargetRef(m_clip_mask_target_idx);
            }
            m_clip_mask_target_idx = new_mask_idx;
            m_clip_mask_layer = owner_layer;
            m_clip_mask_inverted = (operation == Rml::ClipMaskOperation::SetInverse);
            return;
        }

        const int geom_idx = AcquireLayerTarget(uw, uh);
        if (geom_idx < 0) {
            ++g_rdiag.cur.drop_clip;
            ++g_rdiag.total_drop_clip;
            return;
        }
        {
            std::vector<DrawCommand> draws;
            draws.push_back(geom_cmd);
            if (!EmitOffscreenPass(
                    m_layer_pool[static_cast<size_t>(geom_idx)].render_target,
                    m_width, m_height, draws)) {
                ReleaseTargetRef(geom_idx);
                return;
            }
        }

        const int combined_idx = AcquireLayerTarget(uw, uh);
        if (combined_idx < 0) {
            ReleaseTargetRef(geom_idx);
            ++g_rdiag.cur.drop_clip;
            ++g_rdiag.total_drop_clip;
            return;
        }
        {
            std::vector<DrawCommand> draws;
            draws.push_back(MakeMaskEffectCommand(
                m_layer_pool[static_cast<size_t>(geom_idx)].texture,
                m_layer_pool[static_cast<size_t>(m_clip_mask_target_idx)].texture,
                static_cast<float>(m_width),
                static_cast<float>(m_height),
                false,
                m_clip_mask_inverted));
            if (!EmitOffscreenPass(
                    m_layer_pool[static_cast<size_t>(combined_idx)].render_target,
                    m_width, m_height, draws)) {
                ReleaseTargetRef(geom_idx);
                ReleaseTargetRef(combined_idx);
                return;
            }
        }

        ReleaseTargetRef(geom_idx);
        ReleaseTargetRef(m_clip_mask_target_idx);
        m_clip_mask_target_idx = combined_idx;
        m_clip_mask_layer = owner_layer;
        m_clip_mask_inverted = false;
    }

    Rml::CompiledShaderHandle CompileShader(
        const Rml::String& name,
        const Rml::Dictionary& parameters) override {
        if (m_engine == nullptr || m_gradient_material == nullptr) {
            return 0;
        }

        float mode = -1.0f;
        bool repeating = Rml::Get(parameters, "repeating", false);
        filament::math::float4 geom{0.0f, 0.0f, 1.0f, 0.0f};
        float angle = 0.0f;
        const float grad_length = Rml::Get(parameters, "length", 0.0f);

        if (name == "linear-gradient" || name == "repeating-linear-gradient") {
            mode = 0.0f;
            if (name == "repeating-linear-gradient") repeating = true;
            const Rml::Vector2f p0 = Rml::Get(parameters, "p0", Rml::Vector2f(0.0f, 0.0f));
            const Rml::Vector2f p1 = Rml::Get(parameters, "p1", Rml::Vector2f(0.0f, 1.0f));
            const float vx = p1.x - p0.x;
            const float vy = p1.y - p0.y;
            const float len_sq = vx * vx + vy * vy;
            const float inv_len_sq = len_sq > 1e-6f ? (1.0f / len_sq) : 0.0f;
            geom = {p0.x, p0.y, vx * inv_len_sq, vy * inv_len_sq};
        } else if (name == "radial-gradient" || name == "repeating-radial-gradient") {
            mode = 1.0f;
            if (name == "repeating-radial-gradient") repeating = true;
            const Rml::Vector2f center = Rml::Get(parameters, "center", Rml::Vector2f(0.0f, 0.0f));
            const Rml::Vector2f radius = Rml::Get(parameters, "radius", Rml::Vector2f(1.0f, 1.0f));
            geom = {
                center.x,
                center.y,
                1.0f / std::max(std::fabs(radius.x), 1e-5f),
                1.0f / std::max(std::fabs(radius.y), 1e-5f)
            };
        } else if (name == "conic-gradient" || name == "repeating-conic-gradient") {
            mode = 2.0f;
            if (name == "repeating-conic-gradient") repeating = true;
            const Rml::Vector2f center = Rml::Get(parameters, "center", Rml::Vector2f(0.0f, 0.0f));
            angle = Rml::Get(parameters, "angle", 0.0f);
            geom = {center.x, center.y, 0.0f, 0.0f};
        } else {
            return 0;
        }

        const auto stop_it = parameters.find("color_stop_list");
        if (stop_it == parameters.end() ||
            stop_it->second.GetType() != Rml::Variant::COLORSTOPLIST) {
            return 0;
        }
        const Rml::ColorStopList& stops =
            stop_it->second.GetReference<Rml::ColorStopList>();
        if (stops.empty()) {
            return 0;
        }

        float first_stop = 0.0f;
        float inv_span = 1.0f;
        std::array<uint8_t, kGradientLutWidth * 4> lut_rgba{};
        BakeGradientLut(stops, repeating, grad_length, first_stop, inv_span, lut_rgba);

        filament::Texture* ramp_tex = CreateTextureFromRGBA(lut_rgba.data(), kGradientLutWidth, 1);
        if (ramp_tex == nullptr) {
            return 0;
        }

        auto* shader = new (std::nothrow) CompiledShader{};
        if (shader == nullptr) {
            m_engine->destroy(ramp_tex);
            return 0;
        }

        shader->ramp_texture = ramp_tex;
        shader->grad_geom    = geom;
        shader->grad_params  = {mode, 0.0f, repeating ? 1.0f : 0.0f, angle};
        shader->stop_range   = {first_stop, inv_span, 0.0f, 0.0f};

        m_live_textures.insert(ramp_tex);
        m_live_shaders.insert(shader);
        return reinterpret_cast<Rml::CompiledShaderHandle>(shader);
    }

    void RenderShader(
        Rml::CompiledShaderHandle shader_handle,
        Rml::CompiledGeometryHandle geometry_handle,
        Rml::Vector2f translation,
        Rml::TextureHandle /*texture*/) override {
        if (shader_handle == 0 || geometry_handle == 0 || m_gradient_material == nullptr) {
            return;
        }

        auto* shader = reinterpret_cast<CompiledShader*>(shader_handle);
        auto* geom   = reinterpret_cast<CompiledGeometry*>(geometry_handle);
        if (m_live_shaders.find(shader) == m_live_shaders.end() ||
            m_live_geometries.find(geom) == m_live_geometries.end() ||
            shader->ramp_texture == nullptr ||
            m_live_textures.find(shader->ramp_texture) == m_live_textures.end()) {
            return;
        }

        if (IsScissorEmpty()) {
            return;
        }

        ++g_rdiag.cur.pending_rg_g;

        DrawCommand cmd{};
        cmd.kind            = DrawKind::GradientGeometry;
        cmd.geometry        = geom;
        cmd.texture         = shader->ramp_texture;
        cmd.transform       = m_current_transform;
        cmd.translation     = translation;
        cmd.grad_geom       = shader->grad_geom;
        cmd.grad_params     = shader->grad_params;
        cmd.stop_range      = shader->stop_range;
        cmd.scissor_enabled = m_scissor_enabled;
        cmd.scissor_region  = m_scissor_region;

        PushDrawToActiveLayer(cmd);
    }

    void ReleaseShader(Rml::CompiledShaderHandle shader_handle) override {
        if (shader_handle == 0) {
            return;
        }
        auto* shader = reinterpret_cast<CompiledShader*>(shader_handle);
        if (m_live_shaders.erase(shader) > 0) {
            if (shader->ramp_texture != nullptr && m_live_textures.erase(shader->ramp_texture) > 0) {
                m_retired_textures.push_back(
                    RetiredTexture{shader->ramp_texture, m_frame_counter + kResourceRetireFrames});
            }
            delete shader;
        }
    }

    Rml::LayerHandle PushLayer() override {
        if (!m_layers_supported || m_engine == nullptr) {
            return 0;
        }

        FlushPendingClipContent();

        const int target_idx = AcquireLayerTarget(
            static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height));
        if (target_idx < 0) {
            DiagToken(g_rdiag.cur, "PL:FAIL");
            return 0;
        }

        const Rml::LayerHandle handle = m_next_layer_handle++;
        LayerRecord rec{};
        rec.handle = handle;
        rec.target_index = target_idx;
        rec.flushed_once = false;
        m_layer_records.push_back(std::move(rec));
        m_layer_stack.push_back(handle);

        char buf[24];
        std::snprintf(buf, sizeof(buf), "PL(%d:t%d)", static_cast<int>(handle), target_idx);
        DiagToken(g_rdiag.cur, buf);
        return handle;
    }

    void PopLayer() override {
        if (m_layer_stack.size() <= 1) {
            return;
        }

        FlushPendingClipContent();

        const Rml::LayerHandle popped = m_layer_stack.back();
        m_layer_stack.pop_back();

        char buf[20];
        std::snprintf(buf, sizeof(buf), "POP(%d)", static_cast<int>(popped));
        DiagToken(g_rdiag.cur, buf);

        if (LayerRecord* rec = FindLayerRecord(popped)) {
            if (rec->target_index >= 0) {
                ReleaseTargetRef(rec->target_index);
                rec->target_index = -1;
            }
            rec->pending_draws.clear();
        }
    }

    Rml::TextureHandle SaveLayerAsTexture() override {
        if (!m_layers_supported || m_engine == nullptr) {
            return 0;
        }

        FlushPendingClipContent();

        const Rml::LayerHandle active = CurrentLayerHandle();
        if (active == 0) {
            return 0;
        }
        LayerRecord* rec = FindLayerRecord(active);
        if (rec == nullptr || !FlushLayer(*rec)) {
            return 0;
        }

        int x0 = 0, y0 = 0, x1 = m_width, y1 = m_height;
        if (m_scissor_enabled) {
            x0 = std::clamp(m_scissor_region.Left(), 0, m_width);
            y0 = std::clamp(m_scissor_region.Top(), 0, m_height);
            x1 = std::clamp(m_scissor_region.Right(), 0, m_width);
            y1 = std::clamp(m_scissor_region.Bottom(), 0, m_height);
        }
        const int bw = x1 - x0;
        const int bh = y1 - y0;
        if (bw <= 0 || bh <= 0 ||
            static_cast<uint32_t>(bw) > kMaxTextureDim ||
            static_cast<uint32_t>(bh) > kMaxTextureDim) {
            return 0;
        }

        filament::Texture* saved_tex = CreateRenderableTexture(
            static_cast<uint32_t>(bw), static_cast<uint32_t>(bh));
        if (saved_tex == nullptr) {
            return 0;
        }

        filament::RenderTarget* copy_rt = filament::RenderTarget::Builder()
            .texture(filament::RenderTarget::AttachmentPoint::COLOR, saved_tex)
            .build(*m_engine);
        if (copy_rt == nullptr) {
            m_engine->destroy(saved_tex);
            return 0;
        }

        const float inv_w = 1.0f / static_cast<float>(m_width);
        const float inv_h = 1.0f / static_cast<float>(m_height);
        const float u0 = static_cast<float>(x0) * inv_w;
        const float u1 = static_cast<float>(x1) * inv_w;
        const float v_bot = 1.0f - static_cast<float>(y1) * inv_h;
        const float v_top = 1.0f - static_cast<float>(y0) * inv_h;

        std::vector<DrawCommand> pass_draws;
        pass_draws.push_back(MakeCopyEffectCommand(
            m_layer_pool[static_cast<size_t>(rec->target_index)].texture,
            static_cast<float>(bw),
            static_cast<float>(bh),
            filament::math::float4{u0, v_bot, u1 - u0, v_top - v_bot},
            false));

        if (!EmitOffscreenPass(copy_rt, bw, bh, pass_draws)) {
            m_engine->destroy(copy_rt);
            m_engine->destroy(saved_tex);
            return 0;
        }

        ++g_rdiag.cur.slt_calls;
        ++g_rdiag.total_slt;
        g_rdiag.cur.had_bake = true;
        char buf[40];
        std::snprintf(buf, sizeof(buf), "SLT(%dx%d,l%d,cm%d)", bw, bh, static_cast<int>(active), m_clip_mask_enabled ? 1 : 0);
        DiagToken(g_rdiag.cur, buf);

        m_live_textures.insert(saved_tex);
        m_saved_textures.insert(saved_tex);
        m_retired_render_targets.push_back(
            RetiredRenderTarget{copy_rt, saved_tex, m_frame_counter + kResourceRetireFrames});

        return reinterpret_cast<Rml::TextureHandle>(saved_tex);
    }

    Rml::CompiledFilterHandle SaveLayerAsMaskImage() override {
        if (!m_layers_supported || m_engine == nullptr) {
            return 0;
        }

        FlushPendingClipContent();

        const Rml::LayerHandle active = CurrentLayerHandle();
        if (active == 0) {
            return 0;
        }
        LayerRecord* rec = FindLayerRecord(active);
        if (rec == nullptr || !FlushLayer(*rec)) {
            return 0;
        }

        auto* filter = new (std::nothrow) CompiledFilter{};
        if (filter == nullptr) {
            return 0;
        }

        char buf[24];
        std::snprintf(buf, sizeof(buf), "SLM(l%d)", static_cast<int>(active));
        DiagToken(g_rdiag.cur, buf);

        AcquireTargetRef(rec->target_index);
        filter->kind = FilterKind::MaskImage;
        filter->mask_target_index = rec->target_index;
        filter->mask_texture = m_layer_pool[static_cast<size_t>(rec->target_index)].texture;
        m_live_filters.insert(filter);
        return reinterpret_cast<Rml::CompiledFilterHandle>(filter);
    }

    Rml::CompiledFilterHandle CompileFilter(
        const Rml::String& name,
        const Rml::Dictionary& parameters) override {
        if (!m_layers_supported) {
            return 0;
        }

        auto* filter = new (std::nothrow) CompiledFilter{};
        if (filter == nullptr) {
            return 0;
        }

        if (name == "blur") {
            filter->kind = FilterKind::Blur;
            filter->sigma = std::max(0.0f, Rml::Get(parameters, "sigma", 0.0f));
        } else if (name == "drop-shadow") {
            filter->kind = FilterKind::DropShadow;
            filter->sigma = std::max(0.0f, Rml::Get(parameters, "sigma", 0.0f));
            filter->offset = Rml::Get(parameters, "offset", Rml::Vector2f(0.0f, 0.0f));
            const Rml::Colourb col = Rml::Get(parameters, "color", Rml::Colourb(0, 0, 0, 255));
            filter->color_tint = filament::math::float4{
                static_cast<float>(col.red) / 255.0f,
                static_cast<float>(col.green) / 255.0f,
                static_cast<float>(col.blue) / 255.0f,
                static_cast<float>(col.alpha) / 255.0f
            };
        } else if (name == "opacity") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::clamp(Rml::Get(parameters, "value", 1.0f), 0.0f, 1.0f);
            filter->color_tint = filament::math::float4{1.0f, 1.0f, 1.0f, v};
        } else if (name == "brightness") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::max(0.0f, Rml::Get(parameters, "value", 1.0f));
            filter->color_matrix = MakeRowMajorMat4(
                {v, 0.0f, 0.0f, 0.0f},
                {0.0f, v, 0.0f, 0.0f},
                {0.0f, 0.0f, v, 0.0f},
                {0.0f, 0.0f, 0.0f, 1.0f});
        } else if (name == "contrast") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::max(0.0f, Rml::Get(parameters, "value", 1.0f));
            const float off = 0.5f * (1.0f - v);
            filter->color_matrix = MakeRowMajorMat4(
                {v, 0.0f, 0.0f, 0.0f},
                {0.0f, v, 0.0f, 0.0f},
                {0.0f, 0.0f, v, 0.0f},
                {0.0f, 0.0f, 0.0f, 1.0f});
            filter->color_offset = {off, off, off, 0.0f};
        } else if (name == "invert") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::clamp(Rml::Get(parameters, "value", 1.0f), 0.0f, 1.0f);
            const float s = 1.0f - 2.0f * v;
            filter->color_matrix = MakeRowMajorMat4(
                {s, 0.0f, 0.0f, 0.0f},
                {0.0f, s, 0.0f, 0.0f},
                {0.0f, 0.0f, s, 0.0f},
                {0.0f, 0.0f, 0.0f, 1.0f});
            filter->color_offset = {v, v, v, 0.0f};
        } else if (name == "grayscale") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::clamp(Rml::Get(parameters, "value", 1.0f), 0.0f, 1.0f);
            const float iv = 1.0f - v;
            filter->color_matrix = MakeRowMajorMat4(
                {0.2126f * v + iv, 0.7152f * v,      0.0722f * v,      0.0f},
                {0.2126f * v,      0.7152f * v + iv, 0.0722f * v,      0.0f},
                {0.2126f * v,      0.7152f * v,      0.0722f * v + iv, 0.0f},
                {0.0f,             0.0f,             0.0f,             1.0f});
        } else if (name == "sepia") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::clamp(Rml::Get(parameters, "value", 1.0f), 0.0f, 1.0f);
            const float iv = 1.0f - v;
            filter->color_matrix = MakeRowMajorMat4(
                {0.393f * v + iv, 0.769f * v,      0.189f * v,      0.0f},
                {0.349f * v,      0.686f * v + iv, 0.168f * v,      0.0f},
                {0.272f * v,      0.534f * v,      0.131f * v + iv, 0.0f},
                {0.0f,            0.0f,            0.0f,            1.0f});
        } else if (name == "saturate") {
            filter->kind = FilterKind::ColorFilter;
            const float v = std::max(0.0f, Rml::Get(parameters, "value", 1.0f));
            const float iv = 1.0f - v;
            filter->color_matrix = MakeRowMajorMat4(
                {0.2126f * iv + v, 0.7152f * iv,     0.0722f * iv,     0.0f},
                {0.2126f * iv,     0.7152f * iv + v, 0.0722f * iv,     0.0f},
                {0.2126f * iv,     0.7152f * iv,     0.0722f * iv + v, 0.0f},
                {0.0f,             0.0f,             0.0f,             1.0f});
        } else if (name == "hue-rotate") {
            filter->kind = FilterKind::ColorFilter;
            const float angle = Rml::Get(parameters, "value", 0.0f);
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            filter->color_matrix = MakeRowMajorMat4(
                {0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f, 0.0f},
                {0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f, 0.0f},
                {0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f, 0.0f},
                {0.0f,                              0.0f,                              0.0f,                              1.0f});
        } else {
            delete filter;
            return 0;
        }

        m_live_filters.insert(filter);
        return reinterpret_cast<Rml::CompiledFilterHandle>(filter);
    }

    void ReleaseFilter(Rml::CompiledFilterHandle handle) override {
        if (handle == 0) {
            return;
        }
        auto* filter = reinterpret_cast<CompiledFilter*>(handle);
        if (m_live_filters.erase(filter) > 0) {
            if (filter->kind == FilterKind::MaskImage && filter->mask_target_index >= 0) {
                ReleaseTargetRef(filter->mask_target_index);
                filter->mask_target_index = -1;
            }
            delete filter;
        }
    }

    void CompositeLayers(
        Rml::LayerHandle source,
        Rml::LayerHandle destination,
        Rml::BlendMode blend_mode,
        Rml::Span<const Rml::CompiledFilterHandle> filters) override {
        if (!m_layers_supported || m_engine == nullptr) {
            return;
        }

        FlushPendingClipContent();

        std::vector<const CompiledFilter*> active_filters;
        active_filters.reserve(filters.size());
        std::string ftags;
        for (Rml::CompiledFilterHandle fh : filters) {
            if (fh == 0) {
                continue;
            }
            auto* f = reinterpret_cast<CompiledFilter*>(fh);
            if (m_live_filters.find(f) != m_live_filters.end()) {
                active_filters.push_back(f);
                if (f->kind == FilterKind::Blur) { ++g_rdiag.cur.filter_blur; ftags += "B"; }
                else if (f->kind == FilterKind::MaskImage) { ++g_rdiag.cur.filter_mask; ftags += "M"; }
                else if (f->kind == FilterKind::DropShadow) { ++g_rdiag.cur.filter_ds; ftags += "D"; }
                else { ++g_rdiag.cur.filter_cf; ftags += "C"; }
            }
        }

        if (m_clip_mask_enabled && blend_mode == Rml::BlendMode::Replace) {
            ++g_rdiag.cur.cl_rep_while_cm;
            ++g_rdiag.total_cl_rep_while_cm;
        }
        if (!active_filters.empty()) {
            g_rdiag.cur.had_bake = true;
        }

        char cbuf[56];
        std::snprintf(
            cbuf, sizeof(cbuf), "CL(%d>%d,%c,%s,cm%d@%d,sc%d)",
            static_cast<int>(source), static_cast<int>(destination),
            blend_mode == Rml::BlendMode::Replace ? 'R' : 'B',
            ftags.empty() ? "-" : ftags.c_str(),
            m_clip_mask_enabled ? 1 : 0, static_cast<int>(m_clip_mask_layer),
            m_scissor_enabled ? 1 : 0);
        DiagToken(g_rdiag.cur, cbuf);

        int cur_idx = -1;
        bool cur_is_temp = false;

        if (source == 0) {
            cur_idx = SnapshotMainDrawsToLayer();
            if (cur_idx < 0) {
                return;
            }
            cur_is_temp = true;
        } else {
            LayerRecord* src_rec = FindLayerRecord(source);
            if (src_rec == nullptr || !FlushLayer(*src_rec)) {
                return;
            }
            cur_idx = src_rec->target_index;
        }

        const float fw = static_cast<float>(m_width);
        const float fh = static_cast<float>(m_height);
        const uint32_t uw = static_cast<uint32_t>(m_width);
        const uint32_t uh = static_cast<uint32_t>(m_height);
        const filament::math::float4 full_uv{0.0f, 1.0f, 1.0f, -1.0f};
        const bool dst_clipped =
            m_clip_mask_enabled &&
            m_clip_mask_target_idx >= 0 &&
            destination == m_clip_mask_layer &&
            blend_mode == Rml::BlendMode::Blend;

        if (active_filters.size() == 1 &&
            active_filters[0]->kind == FilterKind::MaskImage &&
            active_filters[0]->mask_texture != nullptr &&
            IsTextureAlive(active_filters[0]->mask_texture) &&
            (destination == 0 || blend_mode == Rml::BlendMode::Blend)) {
            const CompiledFilter* mf = active_filters[0];
            filament::Texture* src_tex = m_layer_pool[static_cast<size_t>(cur_idx)].texture;
            DrawCommand mask_cmd = MakeMaskEffectCommand(
                src_tex, mf->mask_texture, fw, fh, destination == 0 && !dst_clipped, false);
            mask_cmd.scissor_enabled = m_scissor_enabled;
            mask_cmd.scissor_region = m_scissor_region;

            m_layer_pool[static_cast<size_t>(cur_idx)].pinned_until_main_view = true;
            if (mf->mask_target_index >= 0 &&
                static_cast<size_t>(mf->mask_target_index) < m_layer_pool.size()) {
                m_layer_pool[static_cast<size_t>(mf->mask_target_index)].pinned_until_main_view = true;
            }

            if (dst_clipped) {
                m_clip_content_layer = destination;
                m_clip_content_draws.push_back(mask_cmd);
            } else if (destination == 0) {
                if (blend_mode == Rml::BlendMode::Replace && !m_scissor_enabled) {
                    ++g_rdiag.cur.clear_main;
                    ++g_rdiag.total_clear_main;
                    m_main_draws.clear();
                }
                m_main_draws.push_back(mask_cmd);
            } else if (LayerRecord* dst_rec = FindLayerRecord(destination)) {
                dst_rec->pending_draws.push_back(mask_cmd);
            }

            if (cur_is_temp) {
                ReleaseTargetRef(cur_idx);
            }
            return;
        }

        const filament::math::float4 uv_clamp = ComputeScissorUvClamp();
        for (const CompiledFilter* f : active_filters) {
            filament::Texture* cur_tex = m_layer_pool[static_cast<size_t>(cur_idx)].texture;
            int next_idx = -1;

            if (f->kind == FilterKind::Blur) {
                if (f->sigma < 0.05f) {
                    continue;
                }
                next_idx = RunGaussianBlur(cur_tex, f->sigma, uv_clamp);
            } else if (f->kind == FilterKind::DropShadow) {
                next_idx = RunDropShadow(cur_tex, *f, uv_clamp);
            } else if (f->kind == FilterKind::MaskImage) {
                if (f->mask_texture == nullptr || !IsTextureAlive(f->mask_texture)) {
                    continue;
                }
                next_idx = AcquireLayerTarget(uw, uh);
                if (next_idx >= 0) {
                    std::vector<DrawCommand> draws;
                    draws.push_back(MakeMaskEffectCommand(
                        cur_tex, f->mask_texture, fw, fh, false, false));
                    if (!EmitOffscreenPass(
                            m_layer_pool[static_cast<size_t>(next_idx)].render_target,
                            m_width, m_height, draws)) {
                        ReleaseTargetRef(next_idx);
                        next_idx = -1;
                    }
                }
            } else if (f->kind == FilterKind::ColorFilter) {
                next_idx = AcquireLayerTarget(uw, uh);
                if (next_idx >= 0) {
                    std::vector<DrawCommand> draws;
                    DrawCommand cmd = MakeCopyEffectCommand(cur_tex, fw, fh, full_uv, false);
                    cmd.color_tint = f->color_tint;
                    cmd.color_matrix = f->color_matrix;
                    cmd.color_offset = f->color_offset;
                    draws.push_back(cmd);
                    if (!EmitOffscreenPass(
                            m_layer_pool[static_cast<size_t>(next_idx)].render_target,
                            m_width, m_height, draws)) {
                        ReleaseTargetRef(next_idx);
                        next_idx = -1;
                    }
                }
            }

            if (next_idx >= 0) {
                if (cur_is_temp) {
                    ReleaseTargetRef(cur_idx);
                }
                cur_idx = next_idx;
                cur_is_temp = true;
            }
        }

        filament::Texture* final_tex = m_layer_pool[static_cast<size_t>(cur_idx)].texture;

        if (dst_clipped) {
            m_layer_pool[static_cast<size_t>(cur_idx)].pinned_until_main_view = true;
            DrawCommand cmd = MakeCopyEffectCommand(final_tex, fw, fh, full_uv, false);
            cmd.scissor_enabled = m_scissor_enabled;
            cmd.scissor_region = m_scissor_region;
            m_clip_content_layer = destination;
            m_clip_content_draws.push_back(cmd);
            if (cur_is_temp) {
                ReleaseTargetRef(cur_idx);
            }
            return;
        }

        if (destination == 0) {
            m_layer_pool[static_cast<size_t>(cur_idx)].pinned_until_main_view = true;
            if (blend_mode == Rml::BlendMode::Replace && !m_scissor_enabled) {
                ++g_rdiag.cur.clear_main;
                ++g_rdiag.total_clear_main;
                m_main_draws.clear();
            }
            DrawCommand cmd = MakeCopyEffectCommand(final_tex, fw, fh, full_uv, true);
            cmd.scissor_enabled = m_scissor_enabled;
            cmd.scissor_region = m_scissor_region;
            m_main_draws.push_back(cmd);
            if (cur_is_temp) {
                ReleaseTargetRef(cur_idx);
            }
            return;
        }

        LayerRecord* dst_rec = FindLayerRecord(destination);
        if (dst_rec == nullptr) {
            if (cur_is_temp) {
                ReleaseTargetRef(cur_idx);
            }
            return;
        }

        if (blend_mode == Rml::BlendMode::Replace) {
            const bool is_full_res_cur =
                m_layer_pool[static_cast<size_t>(cur_idx)].width == uw &&
                m_layer_pool[static_cast<size_t>(cur_idx)].height == uh;

            if (cur_idx != dst_rec->target_index && is_full_res_cur && !m_scissor_enabled) {
                if (!cur_is_temp) {
                    AcquireTargetRef(cur_idx);
                }
                const int old_dst_idx = dst_rec->target_index;
                dst_rec->target_index = cur_idx;
                dst_rec->pending_draws.clear();
                dst_rec->flushed_once = true;
                if (old_dst_idx >= 0) {
                    ReleaseTargetRef(old_dst_idx);
                }
            } else {
                const int fresh_idx = AcquireLayerTarget(uw, uh);
                if (fresh_idx < 0) {
                    if (cur_is_temp) ReleaseTargetRef(cur_idx);
                    return;
                }
                std::vector<DrawCommand> draws;
                DrawCommand copy = MakeCopyEffectCommand(final_tex, fw, fh, full_uv, false);
                copy.scissor_enabled = m_scissor_enabled;
                copy.scissor_region = m_scissor_region;
                draws.push_back(copy);
                if (EmitOffscreenPass(
                        m_layer_pool[static_cast<size_t>(fresh_idx)].render_target,
                        m_width, m_height, draws)) {
                    const int old_dst_idx = dst_rec->target_index;
                    dst_rec->target_index = fresh_idx;
                    dst_rec->pending_draws.clear();
                    dst_rec->flushed_once = true;
                    if (old_dst_idx >= 0) {
                        ReleaseTargetRef(old_dst_idx);
                    }
                } else {
                    ReleaseTargetRef(fresh_idx);
                }
                if (cur_is_temp) {
                    ReleaseTargetRef(cur_idx);
                }
            }
        } else {
            m_layer_pool[static_cast<size_t>(cur_idx)].pinned_until_main_view = true;
            DrawCommand cmd = MakeCopyEffectCommand(final_tex, fw, fh, full_uv, false);
            cmd.scissor_enabled = m_scissor_enabled;
            cmd.scissor_region = m_scissor_region;
            dst_rec->pending_draws.push_back(cmd);
            if (cur_is_temp) {
                ReleaseTargetRef(cur_idx);
            }
        }
    }

private:
    static constexpr uint8_t kWhitePixel[4] = {255, 255, 255, 255};

    bool IsScissorEmpty() const {
        if (!m_scissor_enabled) {
            return false;
        }
        const int x0 = std::clamp(m_scissor_region.Left(), 0, m_width);
        const int y0 = std::clamp(m_scissor_region.Top(), 0, m_height);
        const int x1 = std::clamp(m_scissor_region.Right(), 0, m_width);
        const int y1 = std::clamp(m_scissor_region.Bottom(), 0, m_height);
        return x1 <= x0 || y1 <= y0;
    }

    void PushDrawToActiveLayer(const DrawCommand& cmd) {
        const Rml::LayerHandle active_layer = CurrentLayerHandle();
        if (m_clip_mask_enabled &&
            m_clip_mask_target_idx >= 0 &&
            active_layer == m_clip_mask_layer) {
            if (!m_clip_content_draws.empty() && m_clip_content_layer != active_layer) {
                FlushPendingClipContent();
            }
            m_clip_content_layer = active_layer;
            m_clip_content_draws.push_back(cmd);
            return;
        }

        if (active_layer == 0) {
            m_main_draws.push_back(cmd);
        } else if (LayerRecord* rec = FindLayerRecord(active_layer)) {
            rec->pending_draws.push_back(cmd);
        }
    }

    void FlushPendingClipContent() {
        if (m_clip_content_draws.empty()) {
            return;
        }

        std::vector<DrawCommand> draws = std::move(m_clip_content_draws);
        m_clip_content_draws.clear();
        const Rml::LayerHandle target_layer = m_clip_content_layer;

        if (m_clip_mask_target_idx < 0 ||
            static_cast<size_t>(m_clip_mask_target_idx) >= m_layer_pool.size()) {
            if (target_layer == 0) {
                m_main_draws.insert(m_main_draws.end(), draws.begin(), draws.end());
            } else if (LayerRecord* rec = FindLayerRecord(target_layer)) {
                rec->pending_draws.insert(rec->pending_draws.end(), draws.begin(), draws.end());
            }
            return;
        }

        for (DrawCommand& cmd : draws) {
            if (cmd.kind == DrawKind::EffectQuad) {
                cmd.params0.y = 0.0f;
            }
        }

        const int content_idx = AcquireLayerTarget(
            static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height));
        if (content_idx < 0) {
            ++g_rdiag.cur.drop_clip;
            ++g_rdiag.total_drop_clip;
            DiagToken(g_rdiag.cur, "FCLIP:CAP!");
            return;
        }

        if (!EmitOffscreenPass(
                m_layer_pool[static_cast<size_t>(content_idx)].render_target,
                m_width, m_height, draws)) {
            ReleaseTargetRef(content_idx);
            ++g_rdiag.cur.drop_clip;
            ++g_rdiag.total_drop_clip;
            return;
        }

        m_layer_pool[static_cast<size_t>(content_idx)].pinned_until_main_view = true;
        m_layer_pool[static_cast<size_t>(m_clip_mask_target_idx)].pinned_until_main_view = true;

        DrawCommand masked = MakeMaskEffectCommand(
            m_layer_pool[static_cast<size_t>(content_idx)].texture,
            m_layer_pool[static_cast<size_t>(m_clip_mask_target_idx)].texture,
            static_cast<float>(m_width),
            static_cast<float>(m_height),
            target_layer == 0,
            m_clip_mask_inverted);

        if (target_layer == 0) {
            m_main_draws.push_back(masked);
        } else if (LayerRecord* rec = FindLayerRecord(target_layer)) {
            rec->pending_draws.push_back(masked);
        }

        ReleaseTargetRef(content_idx);
    }

    filament::Material* LoadFirstMaterialAsset(std::initializer_list<const char*> paths) {
        for (const char* path : paths) {
            const std::vector<uint8_t> bytes = ReadSdlAssetBytes(path, false);
            if (!bytes.empty()) {
                return filament::Material::Builder()
                    .package(bytes.data(), bytes.size())
                    .build(*m_engine);
            }
        }
        return nullptr;
    }

    bool CreateUnitQuad() {
        const std::array<Rml::Vertex, 4> verts = {{
            {{0.0f, 0.0f}, {255, 255, 255, 255}, {0.0f, 0.0f}},
            {{1.0f, 0.0f}, {255, 255, 255, 255}, {1.0f, 0.0f}},
            {{1.0f, 1.0f}, {255, 255, 255, 255}, {1.0f, 1.0f}},
            {{0.0f, 1.0f}, {255, 255, 255, 255}, {0.0f, 1.0f}}
        }};
        const std::array<uint32_t, 6> indices = {0, 1, 2, 0, 2, 3};

        const size_t vb_bytes = sizeof(verts);
        const size_t ib_bytes = sizeof(indices);
        auto* vb_copy = new (std::nothrow) uint8_t[vb_bytes];
        auto* ib_copy = new (std::nothrow) uint8_t[ib_bytes];
        if (vb_copy == nullptr || ib_copy == nullptr) {
            delete[] vb_copy;
            delete[] ib_copy;
            return false;
        }

        filament::VertexBuffer* vb = filament::VertexBuffer::Builder()
            .vertexCount(4)
            .bufferCount(1)
            .attribute(filament::VertexAttribute::POSITION, 0,
                       filament::VertexBuffer::AttributeType::FLOAT2,
                       offsetof(Rml::Vertex, position), sizeof(Rml::Vertex))
            .attribute(filament::VertexAttribute::COLOR, 0,
                       filament::VertexBuffer::AttributeType::UBYTE4,
                       offsetof(Rml::Vertex, colour), sizeof(Rml::Vertex))
            .normalized(filament::VertexAttribute::COLOR)
            .attribute(filament::VertexAttribute::UV0, 0,
                       filament::VertexBuffer::AttributeType::FLOAT2,
                       offsetof(Rml::Vertex, tex_coord), sizeof(Rml::Vertex))
            .build(*m_engine);

        filament::IndexBuffer* ib = filament::IndexBuffer::Builder()
            .indexCount(6)
            .bufferType(filament::IndexBuffer::IndexType::UINT)
            .build(*m_engine);

        if (vb == nullptr || ib == nullptr) {
            delete[] vb_copy;
            delete[] ib_copy;
            if (vb != nullptr) m_engine->destroy(vb);
            if (ib != nullptr) m_engine->destroy(ib);
            return false;
        }

        std::memcpy(vb_copy, verts.data(), vb_bytes);
        vb->setBufferAt(*m_engine, 0,
                        filament::VertexBuffer::BufferDescriptor(
                            vb_copy, vb_bytes, FreeAllocatedBuffer));

        std::memcpy(ib_copy, indices.data(), ib_bytes);
        ib->setBuffer(*m_engine,
                      filament::IndexBuffer::BufferDescriptor(
                          ib_copy, ib_bytes, FreeAllocatedBuffer));

        m_unit_quad = CompiledGeometry{vb, ib, 6, 255, 255};
        return true;
    }

    Rml::LayerHandle CurrentLayerHandle() const {
        return m_layer_stack.empty() ? 0 : m_layer_stack.back();
    }

    LayerRecord* FindLayerRecord(Rml::LayerHandle handle) {
        if (handle == 0) {
            return nullptr;
        }
        for (LayerRecord& rec : m_layer_records) {
            if (rec.handle == handle) {
                return &rec;
            }
        }
        return nullptr;
    }

    bool IsTextureAlive(const filament::Texture* tex) const {
        if (tex == nullptr) {
            return false;
        }
        return tex == m_white_texture ||
               m_live_textures.find(const_cast<filament::Texture*>(tex)) != m_live_textures.end() ||
               m_layer_textures.find(const_cast<filament::Texture*>(tex)) != m_layer_textures.end();
    }

    filament::math::float4 ComputeScissorUvClamp() const {
        const float inv_w = 1.0f / static_cast<float>(m_width);
        const float inv_h = 1.0f / static_cast<float>(m_height);
        const float half_u = 0.5f * inv_w;
        const float half_v = 0.5f * inv_h;

        if (!m_scissor_enabled) {
            return {half_u, half_v, 1.0f - half_u, 1.0f - half_v};
        }

        const int x0 = std::clamp(m_scissor_region.Left(), 0, m_width);
        const int y0 = std::clamp(m_scissor_region.Top(), 0, m_height);
        const int x1 = std::clamp(m_scissor_region.Right(), 0, m_width);
        const int y1 = std::clamp(m_scissor_region.Bottom(), 0, m_height);

        const float min_u = std::clamp(static_cast<float>(x0) * inv_w + half_u, 0.0f, 1.0f);
        const float max_u = std::clamp(static_cast<float>(x1) * inv_w - half_u, min_u, 1.0f);
        const float min_v = std::clamp(1.0f - static_cast<float>(y1) * inv_h + half_v, 0.0f, 1.0f);
        const float max_v = std::clamp(1.0f - static_cast<float>(y0) * inv_h - half_v, min_v, 1.0f);
        return {min_u, min_v, max_u, max_v};
    }

    DrawCommand MakeCopyEffectCommand(
        filament::Texture* src_tex,
        float w,
        float h,
        const filament::math::float4& uv_rect,
        bool to_linear) const {
        DrawCommand cmd{};
        cmd.kind = DrawKind::EffectQuad;
        cmd.texture = src_tex;
        cmd.mask_texture = m_white_texture;
        cmd.rect = {0.0f, 0.0f, w, h};
        cmd.uv_rect = uv_rect;
        cmd.params0 = {0.0f, to_linear ? 1.0f : 0.0f, 0.0f, 1.0f};
        cmd.uv_clamp = {0.0f, 0.0f, 1.0f, 1.0f};
        cmd.color_tint = {1.0f, 1.0f, 1.0f, 1.0f};
        cmd.color_matrix = filament::math::mat4f();
        cmd.color_offset = {0.0f, 0.0f, 0.0f, 0.0f};
        return cmd;
    }

    DrawCommand MakeMaskEffectCommand(
        filament::Texture* src_tex,
        filament::Texture* mask_tex,
        float w,
        float h,
        bool to_linear,
        bool invert_mask) const {
        DrawCommand cmd = MakeCopyEffectCommand(
            src_tex, w, h, filament::math::float4{0.0f, 1.0f, 1.0f, -1.0f}, to_linear);
        cmd.mask_texture = mask_tex != nullptr ? mask_tex : m_white_texture;
        cmd.params0.x = 2.0f;
        cmd.params0.z = invert_mask ? 1.0f : 0.0f;
        return cmd;
    }

    int AcquireLayerTarget(uint32_t req_w, uint32_t req_h) {
        m_used_layers_this_frame = true;

        size_t matching_count = 0;
        for (size_t i = 0; i < m_layer_pool.size(); ++i) {
            LayerTarget& lt = m_layer_pool[i];
            if (lt.width == req_w && lt.height == req_h) {
                ++matching_count;
                if (lt.owner_refs == 0 && !lt.pinned_until_main_view &&
                    lt.texture != nullptr && lt.render_target != nullptr) {
                    lt.owner_refs = 1;
                    return static_cast<int>(i);
                }
            }
        }

        const bool is_full_res =
            (req_w == static_cast<uint32_t>(m_width) &&
             req_h == static_cast<uint32_t>(m_height));
        const size_t max_allowed = is_full_res ? kMaxFullResLayerTargets : kMaxHalfResLayerTargets;
        if (matching_count >= max_allowed) {
            ++g_rdiag.cur.cap_hits;
            ++g_rdiag.total_cap_hits;
            return -1;
        }

        filament::Texture* tex = CreateRenderableTexture(req_w, req_h);
        if (tex == nullptr) {
            return -1;
        }
        filament::RenderTarget* rt = filament::RenderTarget::Builder()
            .texture(filament::RenderTarget::AttachmentPoint::COLOR, tex)
            .build(*m_engine);
        if (rt == nullptr) {
            m_engine->destroy(tex);
            return -1;
        }

        m_layer_textures.insert(tex);
        m_layer_pool.push_back(LayerTarget{tex, rt, req_w, req_h, 1, false});
        return static_cast<int>(m_layer_pool.size() - 1);
    }

    void AcquireTargetRef(int idx) {
        if (idx >= 0 && static_cast<size_t>(idx) < m_layer_pool.size()) {
            ++m_layer_pool[static_cast<size_t>(idx)].owner_refs;
        }
    }

    void ReleaseTargetRef(int idx) {
        if (idx >= 0 && static_cast<size_t>(idx) < m_layer_pool.size()) {
            int& refs = m_layer_pool[static_cast<size_t>(idx)].owner_refs;
            if (refs > 0) {
                --refs;
            }
        }
    }

    void TryReclaimIdleLayerTargets() {
        for (const LayerTarget& lt : m_layer_pool) {
            if (lt.owner_refs > 0 || lt.pinned_until_main_view) {
                return;
            }
        }

        for (LayerTarget& lt : m_layer_pool) {
            if (lt.texture != nullptr) {
                m_layer_textures.erase(lt.texture);
            }
            if (lt.render_target != nullptr) {
                m_retired_render_targets.push_back(
                    RetiredRenderTarget{lt.render_target, lt.texture,
                                        m_frame_counter + kResourceRetireFrames});
            }
            if (lt.texture != nullptr) {
                m_retired_textures.push_back(
                    RetiredTexture{lt.texture, m_frame_counter + kResourceRetireFrames});
            }
        }
        m_layer_pool.clear();
        m_idle_layer_frames = 0;
    }

    void InvalidateMaskFilterReferences() {
        for (CompiledFilter* filter : m_live_filters) {
            if (filter != nullptr && filter->kind == FilterKind::MaskImage) {
                filter->mask_target_index = -1;
                filter->mask_texture = nullptr;
            }
        }
    }

    OffscreenPassNode* AcquirePassNode() {
        auto& nodes = m_pass_nodes[m_frame_slot];
        const size_t idx = m_active_pass_count[m_frame_slot];
        if (idx < nodes.size()) {
            ++m_active_pass_count[m_frame_slot];
            return &nodes[idx];
        }

        OffscreenPassNode node{};
        node.scene = m_engine->createScene();
        node.view = m_engine->createView();
        node.camera_entity = utils::EntityManager::get().create();
        node.camera = !node.camera_entity.isNull()
            ? m_engine->createCamera(node.camera_entity)
            : nullptr;
        node.renderable = utils::EntityManager::get().create();

        if (node.scene == nullptr || node.view == nullptr ||
            node.camera == nullptr || node.renderable.isNull()) {
            if (node.view != nullptr) m_engine->destroy(node.view);
            if (node.camera != nullptr) m_engine->destroyCameraComponent(node.camera_entity);
            if (!node.camera_entity.isNull()) utils::EntityManager::get().destroy(node.camera_entity);
            if (node.scene != nullptr) m_engine->destroy(node.scene);
            if (!node.renderable.isNull()) utils::EntityManager::get().destroy(node.renderable);
            return nullptr;
        }

        node.scene->setSkybox(m_clear_skybox);
        node.view->setScene(node.scene);
        node.view->setCamera(node.camera);
        node.view->setBlendMode(filament::View::BlendMode::OPAQUE);
        node.view->setPostProcessingEnabled(false);
        node.view->setShadowingEnabled(false);
        node.view->setFrustumCullingEnabled(false);
        node.view->setScreenSpaceRefractionEnabled(false);
        node.view->setAntiAliasing(filament::View::AntiAliasing::NONE);
        node.view->setDithering(filament::View::Dithering::NONE);

        nodes.push_back(node);
        ++m_active_pass_count[m_frame_slot];
        return &nodes.back();
    }

    bool FlushLayer(LayerRecord& rec) {
        if (rec.target_index < 0) {
            return false;
        }
        if (rec.flushed_once && rec.pending_draws.empty()) {
            return true;
        }

        const float fw = static_cast<float>(m_width);
        const float fh = static_cast<float>(m_height);

        if (rec.flushed_once) {
            const int fresh_idx = AcquireLayerTarget(
                static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height));
            if (fresh_idx < 0) {
                return false;
            }
            std::vector<DrawCommand> draws;
            draws.reserve(rec.pending_draws.size() + 1);
            draws.push_back(MakeCopyEffectCommand(
                m_layer_pool[static_cast<size_t>(rec.target_index)].texture, fw, fh,
                filament::math::float4{0.0f, 1.0f, 1.0f, -1.0f}, false));
            draws.insert(draws.end(), rec.pending_draws.begin(), rec.pending_draws.end());
            rec.pending_draws.clear();

            if (!EmitOffscreenPass(
                    m_layer_pool[static_cast<size_t>(fresh_idx)].render_target,
                    m_width, m_height, draws)) {
                ReleaseTargetRef(fresh_idx);
                return false;
            }
            ReleaseTargetRef(rec.target_index);
            rec.target_index = fresh_idx;
            return true;
        }

        std::vector<DrawCommand> draws = std::move(rec.pending_draws);
        rec.pending_draws.clear();

        if (!EmitOffscreenPass(
                m_layer_pool[static_cast<size_t>(rec.target_index)].render_target,
                m_width, m_height, draws)) {
            return false;
        }
        rec.flushed_once = true;
        return true;
    }

    int SnapshotMainDrawsToLayer() {
        const int snap_idx = AcquireLayerTarget(
            static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height));
        if (snap_idx < 0) {
            return -1;
        }

        std::vector<DrawCommand> draws;
        draws.reserve(m_main_draws.size());
        for (DrawCommand cmd : m_main_draws) {
            if (cmd.kind == DrawKind::EffectQuad) {
                cmd.params0.y = 0.0f;
            }
            draws.push_back(cmd);
        }

        if (!EmitOffscreenPass(
                m_layer_pool[static_cast<size_t>(snap_idx)].render_target,
                m_width, m_height, draws)) {
            ReleaseTargetRef(snap_idx);
            return -1;
        }
        return snap_idx;
    }

    int RunGaussianBlur(
        filament::Texture* src_tex,
        float sigma,
        const filament::math::float4& uv_clamp) {
        const bool use_half_res = (sigma > 4.0f && m_width >= 4 && m_height >= 4);
        const int work_w = use_half_res ? std::max(1, m_width / 2) : m_width;
        const int work_h = use_half_res ? std::max(1, m_height / 2) : m_height;
        const uint32_t uw = static_cast<uint32_t>(work_w);
        const uint32_t uh = static_cast<uint32_t>(work_h);
        const float work_sigma = use_half_res ? (sigma * 0.5f) : sigma;

        const int iterations = work_sigma > 16.0f ? 2 : 1;
        const float iter_sigma = iterations > 1 ? (work_sigma * 0.70710678f) : work_sigma;
        const float step_px = std::max(1.0f, (iter_sigma * 2.5f) / 10.0f);

        const float fw = static_cast<float>(work_w);
        const float fh = static_cast<float>(work_h);
        const float inv_w = 1.0f / fw;
        const float inv_h = 1.0f / fh;
        const filament::math::float4 full_uv{0.0f, 1.0f, 1.0f, -1.0f};
        const filament::math::float4 work_clamp{
            std::max(uv_clamp.x, 0.5f * inv_w),
            std::max(uv_clamp.y, 0.5f * inv_h),
            std::min(uv_clamp.z, 1.0f - 0.5f * inv_w),
            std::min(uv_clamp.w, 1.0f - 0.5f * inv_h)
        };

        filament::Texture* cur_tex = src_tex;
        int last_idx = -1;

        if (use_half_res) {
            const int down_idx = AcquireLayerTarget(uw, uh);
            if (down_idx >= 0) {
                std::vector<DrawCommand> draws;
                draws.push_back(MakeCopyEffectCommand(src_tex, fw, fh, full_uv, false));
                if (EmitOffscreenPass(
                        m_layer_pool[static_cast<size_t>(down_idx)].render_target,
                        work_w, work_h, draws)) {
                    cur_tex = m_layer_pool[static_cast<size_t>(down_idx)].texture;
                    last_idx = down_idx;
                } else {
                    ReleaseTargetRef(down_idx);
                }
            }
        }

        for (int it = 0; it < iterations; ++it) {
            const int h_idx = AcquireLayerTarget(uw, uh);
            if (h_idx < 0) {
                return last_idx;
            }
            {
                std::vector<DrawCommand> draws;
                DrawCommand blur_h = MakeCopyEffectCommand(cur_tex, fw, fh, full_uv, false);
                blur_h.params0 = {1.0f, 0.0f, iter_sigma, step_px};
                blur_h.blur_dir = {inv_w, 0.0f, 0.0f, 0.0f};
                blur_h.uv_clamp = work_clamp;
                draws.push_back(blur_h);
                if (!EmitOffscreenPass(
                        m_layer_pool[static_cast<size_t>(h_idx)].render_target,
                        work_w, work_h, draws)) {
                    ReleaseTargetRef(h_idx);
                    return last_idx;
                }
            }

            if (last_idx >= 0) {
                ReleaseTargetRef(last_idx);
            }

            const int v_idx = AcquireLayerTarget(uw, uh);
            if (v_idx < 0) {
                return h_idx;
            }
            {
                std::vector<DrawCommand> draws;
                DrawCommand blur_v = MakeCopyEffectCommand(
                    m_layer_pool[static_cast<size_t>(h_idx)].texture, fw, fh, full_uv, false);
                blur_v.params0 = {1.0f, 0.0f, iter_sigma, step_px};
                blur_v.blur_dir = {0.0f, inv_h, 0.0f, 0.0f};
                blur_v.uv_clamp = work_clamp;
                draws.push_back(blur_v);
                if (!EmitOffscreenPass(
                        m_layer_pool[static_cast<size_t>(v_idx)].render_target,
                        work_w, work_h, draws)) {
                    ReleaseTargetRef(v_idx);
                    return h_idx;
                }
            }

            ReleaseTargetRef(h_idx);
            cur_tex = m_layer_pool[static_cast<size_t>(v_idx)].texture;
            last_idx = v_idx;
        }
        return last_idx;
    }

    int RunDropShadow(
        filament::Texture* src_tex,
        const CompiledFilter& filter,
        const filament::math::float4& uv_clamp) {
        const float fw = static_cast<float>(m_width);
        const float fh = static_cast<float>(m_height);
        const uint32_t uw = static_cast<uint32_t>(m_width);
        const uint32_t uh = static_cast<uint32_t>(m_height);
        const filament::math::float4 full_uv{0.0f, 1.0f, 1.0f, -1.0f};

        int shadow_idx = AcquireLayerTarget(uw, uh);
        if (shadow_idx < 0) {
            return -1;
        }
        {
            std::vector<DrawCommand> draws;
            DrawCommand tint = MakeCopyEffectCommand(src_tex, fw, fh, full_uv, false);
            tint.rect = {filter.offset.x, filter.offset.y, fw, fh};
            tint.params0 = {3.0f, 0.0f, 0.0f, 1.0f};
            tint.color_tint = filter.color_tint;
            draws.push_back(tint);
            if (!EmitOffscreenPass(
                    m_layer_pool[static_cast<size_t>(shadow_idx)].render_target,
                    m_width, m_height, draws)) {
                ReleaseTargetRef(shadow_idx);
                return -1;
            }
        }

        if (filter.sigma >= 0.05f) {
            const int blurred_idx = RunGaussianBlur(
                m_layer_pool[static_cast<size_t>(shadow_idx)].texture, filter.sigma, uv_clamp);
            if (blurred_idx >= 0) {
                ReleaseTargetRef(shadow_idx);
                shadow_idx = blurred_idx;
            }
        }

        const int merged_idx = AcquireLayerTarget(uw, uh);
        if (merged_idx < 0) {
            ReleaseTargetRef(shadow_idx);
            return -1;
        }
        {
            std::vector<DrawCommand> draws;
            draws.reserve(2);
            draws.push_back(MakeCopyEffectCommand(
                m_layer_pool[static_cast<size_t>(shadow_idx)].texture, fw, fh, full_uv, false));
            draws.push_back(MakeCopyEffectCommand(src_tex, fw, fh, full_uv, false));
            if (!EmitOffscreenPass(
                    m_layer_pool[static_cast<size_t>(merged_idx)].render_target,
                    m_width, m_height, draws)) {
                ReleaseTargetRef(shadow_idx);
                ReleaseTargetRef(merged_idx);
                return -1;
            }
        }

        ReleaseTargetRef(shadow_idx);
        return merged_idx;
    }

    bool EmitOffscreenPass(
        filament::RenderTarget* target_rt,
        int view_w,
        int view_h,
        const std::vector<DrawCommand>& draws) {
        if (target_rt == nullptr || view_w <= 0 || view_h <= 0) {
            ++g_rdiag.cur.drop_pass;
            ++g_rdiag.total_drop_pass;
            return false;
        }

        OffscreenPassNode* node = AcquirePassNode();
        if (node == nullptr) {
            ++g_rdiag.cur.drop_pass;
            ++g_rdiag.total_drop_pass;
            return false;
        }

        node->view->setRenderTarget(target_rt);
        node->view->setViewport({
            0, 0, static_cast<uint32_t>(view_w), static_cast<uint32_t>(view_h)
        });
        node->camera->setProjection(
            filament::Camera::Projection::ORTHO,
            0.0, static_cast<double>(view_w),
            static_cast<double>(view_h), 0.0,
            -10000.0, 10000.0);

        if (!draws.empty()) {
            if (!BuildRenderable(node->renderable, draws, view_w, view_h, false)) {
                ++g_rdiag.cur.drop_pass;
                ++g_rdiag.total_drop_pass;
                return false;
            }
            node->renderable_built = true;
            node->scene->addEntity(node->renderable);
        }
        node->in_scene = true;
        return true;
    }

    void BuildMainRenderable() {
        if (m_main_draws.empty()) {
            return;
        }
        if (BuildRenderable(m_ui_renderables[m_frame_slot], m_main_draws, m_width, m_height, true)) {
            m_renderable_built[m_frame_slot] = true;
            m_ui_scene->addEntity(m_ui_renderables[m_frame_slot]);
        }
    }

    bool BuildRenderable(
        utils::Entity entity,
        const std::vector<DrawCommand>& draws,
        int target_w,
        int target_h,
        bool is_main_view) {
        if (m_engine == nullptr || m_material == nullptr || draws.empty()) {
            return false;
        }

        const size_t draw_count = draws.size();
        size_t need_solid = 0;
        size_t need_textured = 0;
        size_t need_gradient = 0;
        size_t need_effect = 0;

        for (const DrawCommand& cmd : draws) {
            if (cmd.kind == DrawKind::EffectQuad) {
                ++need_effect;
            } else if (cmd.kind == DrawKind::GradientGeometry) {
                ++need_gradient;
            } else if (cmd.texture != nullptr) {
                ++need_textured;
            } else {
                ++need_solid;
            }
        }

        if (!EnsureSolidPool(m_frame_slot, m_solid_used_in_slot + need_solid) ||
            !EnsureTexturedPool(m_frame_slot, m_textured_used_in_slot + need_textured) ||
            !EnsureGradientPool(m_frame_slot, m_gradient_used_in_slot + need_gradient) ||
            !EnsureEffectPool(m_frame_slot, m_effect_used_in_slot + need_effect)) {
            return false;
        }

        filament::RenderableManager::Builder builder(draw_count);
        builder.boundingBox({{-1e6f, -1e6f, -1e6f}, {1e6f, 1e6f, 1e6f}})
               .culling(false)
               .receiveShadows(false)
               .castShadows(false)
               .priority(4);

        for (size_t i = 0; i < draw_count; ++i) {
            const DrawCommand& cmd = draws[i];
            filament::MaterialInstance* mi = nullptr;
            const CompiledGeometry* geom = nullptr;

            if (cmd.kind == DrawKind::EffectQuad) {
                EffectMiSlot& slot = m_effect_mi_pools[m_frame_slot][m_effect_used_in_slot++];
                mi = slot.mi;

                filament::Texture* src_t =
                    (cmd.texture != nullptr && IsTextureAlive(cmd.texture))
                        ? cmd.texture
                        : m_white_texture;
                filament::Texture* msk_t =
                    (cmd.mask_texture != nullptr && IsTextureAlive(cmd.mask_texture))
                        ? cmd.mask_texture
                        : m_white_texture;

                if (slot.bound_source != src_t) {
                    mi->setParameter("sourceTex", src_t, m_sampler);
                    slot.bound_source = src_t;
                }
                if (slot.bound_mask != msk_t) {
                    mi->setParameter("maskTex", msk_t, m_sampler);
                    slot.bound_mask = msk_t;
                }

                mi->setParameter("rect", cmd.rect);
                mi->setParameter("uvRect", cmd.uv_rect);
                mi->setParameter("params0", cmd.params0);
                mi->setParameter("blurDir", cmd.blur_dir);
                mi->setParameter("uvClamp", cmd.uv_clamp);
                mi->setParameter("colorTint", cmd.color_tint);
                mi->setParameter("colorMatrix", cmd.color_matrix);
                mi->setParameter("colorOffset", cmd.color_offset);
                geom = &m_unit_quad;
            } else if (cmd.kind == DrawKind::GradientGeometry) {
                TexturedMiSlot& slot = m_gradient_mi_pools[m_frame_slot][m_gradient_used_in_slot++];
                mi = slot.mi;

                filament::Texture* ramp_t =
                    (cmd.texture != nullptr && IsTextureAlive(cmd.texture))
                        ? cmd.texture
                        : m_white_texture;
                if (slot.bound_texture != ramp_t) {
                    mi->setParameter("ramp", ramp_t, m_sampler);
                    slot.bound_texture = ramp_t;
                }

                filament::math::float4 params = cmd.grad_params;
                params.y = is_main_view ? 1.0f : 0.0f;

                mi->setParameter("transform", cmd.transform);
                mi->setParameter(
                    "translation",
                    filament::math::float2{cmd.translation.x, cmd.translation.y});
                mi->setParameter("gradGeom", cmd.grad_geom);
                mi->setParameter("gradParams", params);
                mi->setParameter("stopRange", cmd.stop_range);
                geom = cmd.geometry;
            } else {
                if (cmd.texture != nullptr) {
                    TexturedMiSlot& slot =
                        m_textured_mi_pools[m_frame_slot][m_textured_used_in_slot++];
                    mi = slot.mi;
                    if (slot.bound_texture != cmd.texture) {
                        mi->setParameter("albedo", cmd.texture, m_sampler);
                        slot.bound_texture = cmd.texture;
                    }
                } else {
                    mi = m_solid_mi_pools[m_frame_slot][m_solid_used_in_slot++];
                }

                mi->setParameter("transform", cmd.transform);
                mi->setParameter(
                    "translation",
                    filament::math::float2{cmd.translation.x, cmd.translation.y});
                mi->setParameter("toLinear", is_main_view ? 1.0f : 0.0f);
                geom = cmd.geometry;
            }

            if (cmd.scissor_enabled) {
                const int x0 = std::clamp(cmd.scissor_region.Left(), 0, target_w);
                const int y0 = std::clamp(cmd.scissor_region.Top(), 0, target_h);
                const int x1 = std::clamp(cmd.scissor_region.Right(), 0, target_w);
                const int y1 = std::clamp(cmd.scissor_region.Bottom(), 0, target_h);
                const uint32_t w = static_cast<uint32_t>(std::max(0, x1 - x0));
                const uint32_t h = static_cast<uint32_t>(std::max(0, y1 - y0));
                const uint32_t filament_bottom = static_cast<uint32_t>(target_h - y1);
                mi->setScissor(static_cast<uint32_t>(x0), filament_bottom, w, h);
            } else {
                mi->unsetScissor();
            }

            const uint16_t order = static_cast<uint16_t>(std::min<size_t>(i, kMaxBlendOrder));
            builder.geometry(
                i,
                filament::RenderableManager::PrimitiveType::TRIANGLES,
                geom->vb,
                geom->ib,
                0,
                geom->index_count);
            builder.material(i, mi);
            builder.blendOrder(i, order);
            builder.globalBlendOrderEnabled(i, true);
        }

        return builder.build(*m_engine, entity) ==
               filament::RenderableManager::Builder::Result::Success;
    }

    filament::Texture* CreateTextureFromRGBA(const uint8_t* rgba, uint32_t w, uint32_t h) {
        if (m_engine == nullptr || rgba == nullptr ||
            w == 0 || h == 0 || w > kMaxTextureDim || h > kMaxTextureDim) {
            return nullptr;
        }

        const size_t byte_count = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        auto* copy = new (std::nothrow) uint8_t[byte_count];
        if (copy == nullptr) {
            return nullptr;
        }

        filament::Texture* tex = filament::Texture::Builder()
            .width(w)
            .height(h)
            .levels(1)
            .sampler(filament::Texture::Sampler::SAMPLER_2D)
            .format(filament::Texture::InternalFormat::RGBA8)
            .usage(filament::Texture::Usage::DEFAULT)
            .build(*m_engine);

        if (tex == nullptr) {
            delete[] copy;
            return nullptr;
        }

        std::memcpy(copy, rgba, byte_count);

        filament::Texture::PixelBufferDescriptor pbd(
            copy, byte_count,
            filament::Texture::Format::RGBA,
            filament::Texture::Type::UBYTE,
            FreeAllocatedBuffer);

        tex->setImage(*m_engine, 0, std::move(pbd));
        return tex;
    }

    filament::Texture* CreateRenderableTexture(uint32_t w, uint32_t h) {
        if (m_engine == nullptr ||
            w == 0 || h == 0 || w > kMaxTextureDim || h > kMaxTextureDim) {
            return nullptr;
        }

        return filament::Texture::Builder()
            .width(w)
            .height(h)
            .levels(1)
            .sampler(filament::Texture::Sampler::SAMPLER_2D)
            .format(filament::Texture::InternalFormat::RGBA8)
            .usage(filament::Texture::Usage::COLOR_ATTACHMENT |
                   filament::Texture::Usage::SAMPLEABLE)
            .build(*m_engine);
    }

    void DetachActiveRenderableFromScene() {
        if (m_in_scene_slot >= 0) {
            const size_t slot = static_cast<size_t>(m_in_scene_slot);
            if (m_ui_scene != nullptr && m_renderable_built[slot]) {
                m_ui_scene->remove(m_ui_renderables[slot]);
            }
            m_in_scene_slot = -1;
        }
    }

    void DestroyRenderableSlot(size_t slot) {
        if (m_engine == nullptr || !m_renderable_built[slot]) {
            return;
        }
        m_engine->getRenderableManager().destroy(m_ui_renderables[slot]);
        m_renderable_built[slot] = false;
    }

    void ClearOffscreenPassRenderables(size_t slot) {
        if (m_engine == nullptr) {
            return;
        }
        for (OffscreenPassNode& node : m_pass_nodes[slot]) {
            if (node.in_scene && node.scene != nullptr && node.renderable_built) {
                node.scene->remove(node.renderable);
            }
            node.in_scene = false;
            if (node.renderable_built) {
                m_engine->getRenderableManager().destroy(node.renderable);
                node.renderable_built = false;
            }
            if (node.view != nullptr) {
                node.view->setRenderTarget(nullptr);
            }
        }
        m_active_pass_count[slot] = 0;
    }

    void DestroyOffscreenPassNodes(size_t slot) {
        ClearOffscreenPassRenderables(slot);
        if (m_engine == nullptr) {
            return;
        }
        for (OffscreenPassNode& node : m_pass_nodes[slot]) {
            if (node.scene != nullptr) {
                node.scene->setSkybox(nullptr);
            }
            if (!node.renderable.isNull()) {
                utils::EntityManager::get().destroy(node.renderable);
            }
            if (node.view != nullptr) {
                m_engine->destroy(node.view);
            }
            if (node.camera != nullptr) {
                m_engine->destroyCameraComponent(node.camera_entity);
            }
            if (!node.camera_entity.isNull()) {
                utils::EntityManager::get().destroy(node.camera_entity);
            }
            if (node.scene != nullptr) {
                m_engine->destroy(node.scene);
            }
        }
        m_pass_nodes[slot].clear();
    }

    void DestroyEffectPool(size_t slot) {
        if (m_engine == nullptr) {
            return;
        }
        for (EffectMiSlot& entry : m_effect_mi_pools[slot]) {
            if (entry.mi != nullptr) m_engine->destroy(entry.mi);
        }
        m_effect_mi_pools[slot].clear();
    }

    void DestroyAllMaterialInstancePools() {
        if (m_engine == nullptr) {
            return;
        }
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            for (filament::MaterialInstance* mi : m_solid_mi_pools[s]) {
                if (mi != nullptr) m_engine->destroy(mi);
            }
            m_solid_mi_pools[s].clear();

            for (TexturedMiSlot& entry : m_textured_mi_pools[s]) {
                if (entry.mi != nullptr) m_engine->destroy(entry.mi);
            }
            m_textured_mi_pools[s].clear();

            for (TexturedMiSlot& entry : m_gradient_mi_pools[s]) {
                if (entry.mi != nullptr) m_engine->destroy(entry.mi);
            }
            m_gradient_mi_pools[s].clear();

            DestroyEffectPool(s);
        }
    }

    void DestroyAllLayerTargets() {
        if (m_engine == nullptr) {
            return;
        }
        for (LayerTarget& lt : m_layer_pool) {
            if (lt.render_target != nullptr) m_engine->destroy(lt.render_target);
            if (lt.texture != nullptr) m_engine->destroy(lt.texture);
        }
        m_layer_pool.clear();
        m_layer_textures.clear();
    }

    void RetireStaleMaterialInstances(size_t slot) {
        if (m_engine == nullptr) {
            return;
        }

        auto retire_textured = [this](std::vector<TexturedMiSlot>& pool) {
            std::erase_if(pool, [this](const TexturedMiSlot& entry) {
                if (entry.bound_texture != nullptr && !IsTextureAlive(entry.bound_texture)) {
                    if (entry.mi != nullptr) m_engine->destroy(entry.mi);
                    return true;
                }
                return false;
            });
        };

        retire_textured(m_textured_mi_pools[slot]);
        retire_textured(m_gradient_mi_pools[slot]);

        std::erase_if(m_effect_mi_pools[slot], [this](const EffectMiSlot& entry) {
            const bool src_dead = entry.bound_source != nullptr && !IsTextureAlive(entry.bound_source);
            const bool msk_dead = entry.bound_mask != nullptr && !IsTextureAlive(entry.bound_mask);
            if (src_dead || msk_dead) {
                if (entry.mi != nullptr) m_engine->destroy(entry.mi);
                return true;
            }
            return false;
        });
    }

    bool IsTextureStillReferenced(const filament::Texture* tex) const {
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            for (const TexturedMiSlot& entry : m_textured_mi_pools[s]) {
                if (entry.bound_texture == tex) return true;
            }
            for (const TexturedMiSlot& entry : m_gradient_mi_pools[s]) {
                if (entry.bound_texture == tex) return true;
            }
            for (const EffectMiSlot& entry : m_effect_mi_pools[s]) {
                if (entry.bound_source == tex || entry.bound_mask == tex) return true;
            }
        }
        for (const RetiredRenderTarget& rrt : m_retired_render_targets) {
            if (rrt.attached_tex == tex) return true;
        }
        return false;
    }

    void FlushReadyRetiredResources() {
        if (m_engine == nullptr) {
            return;
        }

        std::erase_if(m_retired_render_targets, [this](const RetiredRenderTarget& item) {
            if (m_frame_counter < item.destroy_after_frame) {
                return false;
            }
            if (item.rt != nullptr) {
                m_engine->destroy(item.rt);
            }
            return true;
        });

        std::erase_if(m_retired_geometries, [this](const RetiredGeometry& item) {
            if (m_frame_counter < item.destroy_after_frame) {
                return false;
            }
            if (item.geom != nullptr) {
                if (item.geom->vb != nullptr) m_engine->destroy(item.geom->vb);
                if (item.geom->ib != nullptr) m_engine->destroy(item.geom->ib);
                delete item.geom;
            }
            return true;
        });

        std::erase_if(m_retired_textures, [this](const RetiredTexture& item) {
            if (m_frame_counter < item.destroy_after_frame) {
                return false;
            }
            if (item.tex != nullptr && IsTextureStillReferenced(item.tex)) {
                return false;
            }
            if (item.tex != nullptr) {
                m_engine->destroy(item.tex);
            }
            return true;
        });
    }

    void ForceFlushAllRetired() {
        if (m_engine == nullptr) {
            return;
        }

        for (RetiredRenderTarget& item : m_retired_render_targets) {
            if (item.rt != nullptr) m_engine->destroy(item.rt);
        }
        m_retired_render_targets.clear();

        for (RetiredGeometry& item : m_retired_geometries) {
            if (item.geom != nullptr) {
                if (item.geom->vb != nullptr) m_engine->destroy(item.geom->vb);
                if (item.geom->ib != nullptr) m_engine->destroy(item.geom->ib);
                delete item.geom;
            }
        }
        m_retired_geometries.clear();

        for (RetiredTexture& item : m_retired_textures) {
            if (item.tex != nullptr) m_engine->destroy(item.tex);
        }
        m_retired_textures.clear();
    }

    bool EnsureSolidPool(size_t slot, size_t count) {
        auto& pool = m_solid_mi_pools[slot];
        if (pool.size() >= count) {
            return true;
        }
        pool.reserve(count);
        while (pool.size() < count) {
            filament::MaterialInstance* mi = m_material->createInstance();
            if (mi == nullptr) return false;
            mi->setParameter("albedo", m_white_texture, m_sampler);
            pool.push_back(mi);
        }
        return true;
    }

    bool EnsureTexturedPool(size_t slot, size_t count) {
        auto& pool = m_textured_mi_pools[slot];
        if (pool.size() >= count) {
            return true;
        }
        pool.reserve(count);
        while (pool.size() < count) {
            filament::MaterialInstance* mi = m_material->createInstance();
            if (mi == nullptr) return false;
            pool.push_back(TexturedMiSlot{mi, nullptr});
        }
        return true;
    }

    bool EnsureGradientPool(size_t slot, size_t count) {
        if (count == 0) {
            return true;
        }
        if (m_gradient_material == nullptr) {
            return false;
        }
        auto& pool = m_gradient_mi_pools[slot];
        if (pool.size() >= count) {
            return true;
        }
        pool.reserve(count);
        while (pool.size() < count) {
            filament::MaterialInstance* mi = m_gradient_material->createInstance();
            if (mi == nullptr) return false;
            pool.push_back(TexturedMiSlot{mi, nullptr});
        }
        return true;
    }

    bool EnsureEffectPool(size_t slot, size_t count) {
        if (count == 0) {
            return true;
        }
        if (m_effect_material == nullptr) {
            return false;
        }
        auto& pool = m_effect_mi_pools[slot];
        if (pool.size() >= count) {
            return true;
        }
        pool.reserve(count);
        while (pool.size() < count) {
            filament::MaterialInstance* mi = m_effect_material->createInstance();
            if (mi == nullptr) return false;
            pool.push_back(EffectMiSlot{mi, nullptr, nullptr});
        }
        return true;
    }

    filament::Engine* m_engine = nullptr;
    int m_width = 1;
    int m_height = 1;

    filament::Material* m_material = nullptr;
    filament::Material* m_effect_material = nullptr;
    filament::Material* m_gradient_material = nullptr;
    filament::Skybox* m_clear_skybox = nullptr;
    bool m_layers_supported = false;

    filament::Texture* m_white_texture = nullptr;
    filament::TextureSampler m_sampler;
    filament::ColorGrading* m_color_grading = nullptr;
    CompiledGeometry m_unit_quad{};

    filament::Scene* m_ui_scene = nullptr;
    filament::View* m_ui_view = nullptr;
    filament::Camera* m_ui_camera = nullptr;
    utils::Entity m_ui_camera_entity{};

    std::array<utils::Entity, kFrameRingSize> m_ui_renderables{};
    std::array<bool, kFrameRingSize> m_renderable_built{};
    int m_in_scene_slot = -1;

    std::array<std::vector<OffscreenPassNode>, kFrameRingSize> m_pass_nodes;
    std::array<size_t, kFrameRingSize> m_active_pass_count{};
    std::vector<LayerTarget> m_layer_pool;
    std::unordered_set<filament::Texture*> m_layer_textures;
    bool m_used_layers_this_frame = false;
    uint32_t m_idle_layer_frames = 0;

    std::array<std::vector<filament::MaterialInstance*>, kFrameRingSize> m_solid_mi_pools;
    std::array<std::vector<TexturedMiSlot>, kFrameRingSize> m_textured_mi_pools;
    std::array<std::vector<TexturedMiSlot>, kFrameRingSize> m_gradient_mi_pools;
    std::array<std::vector<EffectMiSlot>, kFrameRingSize> m_effect_mi_pools;

    size_t m_solid_used_in_slot = 0;
    size_t m_textured_used_in_slot = 0;
    size_t m_gradient_used_in_slot = 0;
    size_t m_effect_used_in_slot = 0;

    std::vector<DrawCommand> m_main_draws;
    std::vector<DrawCommand> m_clip_content_draws;
    Rml::LayerHandle m_clip_content_layer = 0;
    bool m_clip_mask_enabled = false;
    bool m_clip_mask_inverted = false;
    int m_clip_mask_target_idx = -1;
    Rml::LayerHandle m_clip_mask_layer = 0;

    std::vector<LayerRecord> m_layer_records;
    std::vector<Rml::LayerHandle> m_layer_stack;
    Rml::LayerHandle m_next_layer_handle = 1;

    std::unordered_set<CompiledGeometry*> m_live_geometries;
    std::unordered_set<filament::Texture*> m_live_textures;
    std::unordered_set<filament::Texture*> m_saved_textures;
    std::unordered_set<CompiledFilter*> m_live_filters;
    std::unordered_set<CompiledShader*> m_live_shaders;

    size_t m_frame_slot = 0;
    uint64_t m_frame_counter = 0;
    bool m_rendered_since_prep = true;
    std::vector<RetiredRenderTarget> m_retired_render_targets;
    std::vector<RetiredGeometry> m_retired_geometries;
    std::vector<RetiredTexture> m_retired_textures;

    bool m_scissor_enabled = false;
    Rml::Rectanglei m_scissor_region{};
    filament::math::mat4f m_current_transform{};
};

FilamentRmlRenderInterface* g_active_renderer = nullptr;

class RmlRendererModule final : public api::Module {
public:
    const char* name() const override { return "rml_renderer"; }

    void onInit() override {
        g_rdiag = RenderDiagGlobal{};
        api::provide("render_diag", &g_render_diag_service);

        filament::Engine* engine = api::engine();
        if (engine == nullptr) {
            return;
        }

        auto renderer = std::make_unique<FilamentRmlRenderInterface>(
            engine, api::width(), api::height());
        if (!renderer->Init()) {
            return;
        }

        m_renderer = std::move(renderer);
        g_active_renderer = m_renderer.get();
        Rml::SetRenderInterface(m_renderer.get());
    }

    void onResize(int w, int h, float /*dpi*/) override {
        if (m_renderer != nullptr) {
            m_renderer->Resize(w, h);
        }
    }

    void onRender(filament::Renderer* renderer) override {
        if (m_renderer != nullptr && renderer != nullptr) {
            m_renderer->Render(renderer);
        }
    }

    void onLowMemory() override {
        if (m_renderer != nullptr) {
            m_renderer->TrimMemory();
        }
    }

    void onShutdown() override {
        api::removeService("render_diag");
        g_active_renderer = nullptr;
        if (m_renderer != nullptr) {
            if (Rml::GetRenderInterface() == m_renderer.get()) {
                Rml::SetRenderInterface(nullptr);
            }
            m_renderer->Shutdown();
            m_renderer.reset();
        }
    }

private:
    std::unique_ptr<FilamentRmlRenderInterface> m_renderer;
};

class RmlFramePrepModule final : public api::Module {
public:
    const char* name() const override { return "rml_frame_prep"; }

    void onUpdate(float /*dt*/) override {
        if (g_active_renderer == nullptr) {
            return;
        }
        Rml::Context* ctx = api::rml();
        if (ctx == nullptr) {
            return;
        }
        g_active_renderer->PrepareFrame(ctx);
    }
};

} // namespace

REGISTER_MODULE_EX(RmlRendererModule, -10, 1000)
REGISTER_MODULE_EX(RmlFramePrepModule, 9000, 999)
