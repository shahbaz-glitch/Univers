#include <SDL3/SDL.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/RenderInterface.h>

#include <filament/Box.h>
#include <filament/Camera.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/Material.h>
#include <filament/MaterialInstance.h>
#include <filament/RenderableManager.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Texture.h>
#include <filament/TextureSampler.h>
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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <unordered_set>
#include <vector>

namespace {

static_assert(sizeof(Rml::Vertex) == 20, "Unexpected Rml::Vertex layout");
static_assert(offsetof(Rml::Vertex, position) == 0, "Unexpected Rml::Vertex::position offset");
static_assert(offsetof(Rml::Vertex, colour) == 8, "Unexpected Rml::Vertex::colour offset");
static_assert(offsetof(Rml::Vertex, tex_coord) == 12, "Unexpected Rml::Vertex::tex_coord offset");
static_assert(sizeof(int) == sizeof(uint32_t), "Expected 32-bit RmlUi index type");

constexpr const char* kRmlMaterialAssetPath = "materials/rml_ui.filamat";
constexpr uint32_t kMaxTextureDim = 8192;
constexpr size_t kMaxBlendOrder = 32767;
constexpr size_t kFrameRingSize = 3;
constexpr uint64_t kResourceRetireFrames = 5;
constexpr size_t kLowMemoryPoolFloor = 16;

void FreeAllocatedBuffer(void* buffer, size_t, void*) {
    delete[] static_cast<uint8_t*>(buffer);
}

std::vector<uint8_t> ReadSdlAssetBytes(const char* path) {
    SDL_IOStream* io = SDL_IOFromFile(path, "rb");
    if (io == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "RmlFilament: failed to open '%s': %s", path, SDL_GetError());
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

class FilamentRmlRenderInterface final : public Rml::RenderInterface {
public:
    struct CompiledGeometry {
        filament::VertexBuffer* vb = nullptr;
        filament::IndexBuffer* ib = nullptr;
        uint32_t index_count = 0;
    };

    struct DrawCommand {
        CompiledGeometry* geometry = nullptr;
        filament::Texture* texture = nullptr;
        filament::math::mat4f transform;
        Rml::Vector2f translation{0.0f, 0.0f};
        bool scissor_enabled = false;
        Rml::Rectanglei scissor_region{};
    };

    struct TexturedMiSlot {
        filament::MaterialInstance* mi = nullptr;
        filament::Texture* bound_texture = nullptr;
    };

    struct RetiredGeometry {
        CompiledGeometry* geom = nullptr;
        uint64_t destroy_after_frame = 0;
    };

    struct RetiredTexture {
        filament::Texture* tex = nullptr;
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

        const std::vector<uint8_t> mat_bytes = ReadSdlAssetBytes(kRmlMaterialAssetPath);
        if (mat_bytes.empty()) {
            return false;
        }

        m_material = filament::Material::Builder()
            .package(mat_bytes.data(), mat_bytes.size())
            .build(*m_engine);
        if (m_material == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: failed to build rml_ui material.");
            Shutdown();
            return false;
        }

        m_white_texture = CreateTextureFromRGBA(kWhitePixel, 1, 1);
        if (m_white_texture == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: failed to create 1x1 white texture.");
            Shutdown();
            return false;
        }

        m_ui_scene = m_engine->createScene();
        m_ui_view = m_engine->createView();
        m_ui_camera_entity = utils::EntityManager::get().create();
        m_ui_camera = !m_ui_camera_entity.isNull()
            ? m_engine->createCamera(m_ui_camera_entity)
            : nullptr;

        bool entities_ok = true;
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            m_ui_renderables[s] = utils::EntityManager::get().create();
            m_renderable_built[s] = false;
            if (m_ui_renderables[s].isNull()) {
                entities_ok = false;
            }
        }

        if (m_ui_scene == nullptr || m_ui_view == nullptr ||
            m_ui_camera == nullptr || !entities_ok) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: failed to allocate Filament UI scene/view/camera.");
            Shutdown();
            return false;
        }

        m_ui_view->setScene(m_ui_scene);
        m_ui_view->setCamera(m_ui_camera);
        m_ui_view->setBlendMode(filament::View::BlendMode::TRANSLUCENT);
        m_ui_view->setPostProcessingEnabled(false);
        m_ui_view->setShadowingEnabled(false);
        m_ui_view->setFrustumCullingEnabled(false);
        m_ui_view->setScreenSpaceRefractionEnabled(false);
        m_ui_view->setAntiAliasing(filament::View::AntiAliasing::NONE);
        m_ui_view->setDithering(filament::View::Dithering::NONE);

        Resize(m_width, m_height);
        return true;
    }

    void Shutdown() {
        if (m_engine == nullptr) {
            return;
        }

        DetachActiveRenderableFromScene();
        m_engine->flushAndWait();

        // 1. Destroy all Renderables first
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            DestroyRenderableSlot(s);
        }

        // 2. Destroy all MaterialInstances BEFORE destroying any Texture
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            for (filament::MaterialInstance* mi : m_solid_mi_pools[s]) {
                if (mi != nullptr) m_engine->destroy(mi);
            }
            m_solid_mi_pools[s].clear();

            for (TexturedMiSlot& entry : m_textured_mi_pools[s]) {
                if (entry.mi != nullptr) m_engine->destroy(entry.mi);
            }
            m_textured_mi_pools[s].clear();
        }

        // 3. Flush all retired geometries & textures
        ForceFlushAllRetired();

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

        if (m_white_texture != nullptr) {
            m_engine->destroy(m_white_texture);
            m_white_texture = nullptr;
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

        m_draw_commands.clear();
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
            RetireStaleTexturedMaterialInstances(s);
        }

        for (size_t s = 0; s < kFrameRingSize; ++s) {
            auto& solid = m_solid_mi_pools[s];
            while (solid.size() > kLowMemoryPoolFloor) {
                filament::MaterialInstance* mi = solid.back();
                solid.pop_back();
                if (mi != nullptr) m_engine->destroy(mi);
            }
            solid.shrink_to_fit();

            auto& textured = m_textured_mi_pools[s];
            while (textured.size() > kLowMemoryPoolFloor) {
                filament::MaterialInstance* mi = textured.back().mi;
                textured.pop_back();
                if (mi != nullptr) m_engine->destroy(mi);
            }
            textured.shrink_to_fit();
        }

        ForceFlushAllRetired();

        m_draw_commands.clear();
        m_draw_commands.shrink_to_fit();
    }

    void Resize(int width, int height) {
        m_width = std::max(1, width);
        m_height = std::max(1, height);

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

    // Must run strictly BEFORE filament::Renderer::beginFrame() so all
    // Texture::setImage, VertexBuffer, MaterialInstance, and RenderableManager
    // mutations are committed cleanly before the render pass starts.
    void PrepareFrame(Rml::Context* ctx) {
        if (m_engine == nullptr || ctx == nullptr) {
            return;
        }

        DetachActiveRenderableFromScene();

        // Only rotate the ring and advance GPU retirement when the previous
        // prepared frame was actually submitted via beginFrame()/endFrame().
        if (m_rendered_since_prep) {
            ++m_frame_counter;
            m_frame_slot = (m_frame_slot + 1) % kFrameRingSize;
            m_rendered_since_prep = false;
        }

        // 1. Destroy the recycled slot's Renderable first
        DestroyRenderableSlot(m_frame_slot);

        // 2. Destroy any MaterialInstance in this slot still referencing a released texture
        RetireStaleTexturedMaterialInstances(m_frame_slot);

        // 3. Only destroy retired geometries/textures after >= 5 submitted frames AND 0 MI refs
        FlushReadyRetiredResources();

        m_draw_commands.clear();
        m_scissor_enabled = false;
        m_scissor_region = {};
        m_current_transform = filament::math::mat4f();

        ctx->Update();
        ctx->Render();

        BuildFrameRenderable();
    }

    // Must ONLY call renderer->render(view) — zero engine/resource mutations inside beginFrame().
    void Render(filament::Renderer* renderer) {
        m_rendered_since_prep = true;
        if (renderer != nullptr && m_ui_view != nullptr && m_in_scene_slot >= 0) {
            renderer->render(m_ui_view);
        }
    }

    // -------------------------------------------------------------------------
    // Rml::RenderInterface Implementation (RmlUi 6.3)
    // -------------------------------------------------------------------------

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
        const uint32_t index_count = static_cast<uint32_t>(indices.size());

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

        auto* geom = new (std::nothrow) CompiledGeometry{vb, ib, index_count};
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
            return;
        }

        filament::Texture* tex = nullptr;
        if (texture != 0) {
            auto* candidate = reinterpret_cast<filament::Texture*>(texture);
            if (m_live_textures.find(candidate) == m_live_textures.end()) {
                return;
            }
            tex = candidate;
        }

        if (m_scissor_enabled) {
            const int x0 = std::clamp(m_scissor_region.Left(), 0, m_width);
            const int y0 = std::clamp(m_scissor_region.Top(), 0, m_height);
            const int x1 = std::clamp(m_scissor_region.Right(), 0, m_width);
            const int y1 = std::clamp(m_scissor_region.Bottom(), 0, m_height);
            if (x1 <= x0 || y1 <= y0) {
                return;
            }
        }

        DrawCommand cmd{};
        cmd.geometry = geom;
        cmd.texture = tex;
        cmd.transform = m_current_transform;
        cmd.translation = translation;
        cmd.scissor_enabled = m_scissor_enabled;
        cmd.scissor_region = m_scissor_region;
        m_draw_commands.push_back(cmd);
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
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "RmlFilament: failed to decode '%s' (%dx%d).",
                        source.c_str(), w, h);
            if (pixels != nullptr) {
                stbi_image_free(pixels);
            }
            return 0;
        }

        // Premultiply RGB by Alpha to match RmlUi 6.3 and Filament transparent blending.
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

private:
    static constexpr uint8_t kWhitePixel[4] = {255, 255, 255, 255};

    void BuildFrameRenderable() {
        if (m_engine == nullptr || m_material == nullptr || m_draw_commands.empty()) {
            return;
        }

        const size_t draw_count = m_draw_commands.size();
        size_t solid_needed = 0;
        size_t textured_needed = 0;
        for (const DrawCommand& cmd : m_draw_commands) {
            if (cmd.texture != nullptr) {
                ++textured_needed;
            } else {
                ++solid_needed;
            }
        }

        if (!EnsureSolidPool(m_frame_slot, solid_needed) ||
            !EnsureTexturedPool(m_frame_slot, textured_needed)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: MaterialInstance pool allocation failed.");
            return;
        }

        filament::RenderableManager::Builder builder(draw_count);
        builder.boundingBox({{-1e6f, -1e6f, -1e6f}, {1e6f, 1e6f, 1e6f}})
               .culling(false)
               .receiveShadows(false)
               .castShadows(false)
               .priority(4);

        size_t solid_idx = 0;
        size_t textured_idx = 0;

        for (size_t i = 0; i < draw_count; ++i) {
            const DrawCommand& cmd = m_draw_commands[i];
            filament::MaterialInstance* mi = nullptr;

            if (cmd.texture != nullptr) {
                TexturedMiSlot& slot = m_textured_mi_pools[m_frame_slot][textured_idx++];
                mi = slot.mi;
                if (slot.bound_texture != cmd.texture) {
                    mi->setParameter("albedo", cmd.texture, m_sampler);
                    slot.bound_texture = cmd.texture;
                }
            } else {
                mi = m_solid_mi_pools[m_frame_slot][solid_idx++];
            }

            mi->setParameter("transform", cmd.transform);
            mi->setParameter(
                "translation",
                filament::math::float2{cmd.translation.x, cmd.translation.y});

            if (cmd.scissor_enabled) {
                const int x0 = std::clamp(cmd.scissor_region.Left(), 0, m_width);
                const int y0 = std::clamp(cmd.scissor_region.Top(), 0, m_height);
                const int x1 = std::clamp(cmd.scissor_region.Right(), 0, m_width);
                const int y1 = std::clamp(cmd.scissor_region.Bottom(), 0, m_height);
                const uint32_t w = static_cast<uint32_t>(std::max(0, x1 - x0));
                const uint32_t h = static_cast<uint32_t>(std::max(0, y1 - y0));
                const uint32_t filament_bottom = static_cast<uint32_t>(m_height - y1);
                mi->setScissor(static_cast<uint32_t>(x0), filament_bottom, w, h);
            } else {
                mi->unsetScissor();
            }

            const uint16_t order = static_cast<uint16_t>(std::min<size_t>(i, kMaxBlendOrder));
            builder.geometry(
                i,
                filament::RenderableManager::PrimitiveType::TRIANGLES,
                cmd.geometry->vb,
                cmd.geometry->ib,
                0,
                cmd.geometry->index_count);
            builder.material(i, mi);
            builder.blendOrder(i, order);
            builder.globalBlendOrderEnabled(i, true);
        }

        if (builder.build(*m_engine, m_ui_renderables[m_frame_slot]) ==
            filament::RenderableManager::Builder::Result::Success) {
            m_renderable_built[m_frame_slot] = true;
            m_ui_scene->addEntity(m_ui_renderables[m_frame_slot]);
            m_in_scene_slot = static_cast<int>(m_frame_slot);
        } else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: RenderableManager::Builder::build failed.");
        }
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

    void DetachActiveRenderableFromScene() {
        if (m_in_scene_slot >= 0) {
            if (m_ui_scene != nullptr) {
                m_ui_scene->remove(m_ui_renderables[static_cast<size_t>(m_in_scene_slot)]);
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

    void RetireStaleTexturedMaterialInstances(size_t slot) {
        if (m_engine == nullptr) {
            return;
        }
        auto& pool = m_textured_mi_pools[slot];
        std::erase_if(pool, [this](const TexturedMiSlot& entry) {
            if (entry.bound_texture != nullptr &&
                m_live_textures.find(entry.bound_texture) == m_live_textures.end()) {
                if (entry.mi != nullptr) {
                    m_engine->destroy(entry.mi);
                }
                return true;
            }
            return false;
        });
    }

    bool IsTextureBoundInAnyPool(const filament::Texture* tex) const {
        for (size_t s = 0; s < kFrameRingSize; ++s) {
            for (const TexturedMiSlot& entry : m_textured_mi_pools[s]) {
                if (entry.bound_texture == tex) {
                    return true;
                }
            }
        }
        return false;
    }

    void FlushReadyRetiredResources() {
        if (m_engine == nullptr) {
            return;
        }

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
            if (item.tex != nullptr && IsTextureBoundInAnyPool(item.tex)) {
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
        for (RetiredGeometry& item : m_retired_geometries) {
            if (item.geom != nullptr) {
                if (item.geom->vb != nullptr) m_engine->destroy(item.geom->vb);
                if (item.geom->ib != nullptr) m_engine->destroy(item.geom->ib);
                delete item.geom;
            }
        }
        m_retired_geometries.clear();

        for (RetiredTexture& item : m_retired_textures) {
            if (item.tex != nullptr) {
                m_engine->destroy(item.tex);
            }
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
            if (mi == nullptr) {
                return false;
            }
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
            if (mi == nullptr) {
                return false;
            }
            pool.push_back(TexturedMiSlot{mi, nullptr});
        }
        return true;
    }

    filament::Engine* m_engine = nullptr;
    int m_width = 1;
    int m_height = 1;

    filament::Material* m_material = nullptr;
    filament::Texture* m_white_texture = nullptr;
    filament::TextureSampler m_sampler;

    filament::Scene* m_ui_scene = nullptr;
    filament::View* m_ui_view = nullptr;
    filament::Camera* m_ui_camera = nullptr;
    utils::Entity m_ui_camera_entity{};

    std::array<utils::Entity, kFrameRingSize> m_ui_renderables{};
    std::array<bool, kFrameRingSize> m_renderable_built{};
    int m_in_scene_slot = -1;

    std::array<std::vector<filament::MaterialInstance*>, kFrameRingSize> m_solid_mi_pools;
    std::array<std::vector<TexturedMiSlot>, kFrameRingSize> m_textured_mi_pools;

    std::vector<DrawCommand> m_draw_commands;
    std::unordered_set<CompiledGeometry*> m_live_geometries;
    std::unordered_set<filament::Texture*> m_live_textures;

    size_t m_frame_slot = 0;
    uint64_t m_frame_counter = 0;
    bool m_rendered_since_prep = true;
    std::vector<RetiredGeometry> m_retired_geometries;
    std::vector<RetiredTexture> m_retired_textures;

    bool m_scissor_enabled = false;
    Rml::Rectanglei m_scissor_region{};
    filament::math::mat4f m_current_transform{};
};

FilamentRmlRenderInterface* g_active_renderer = nullptr;

// -----------------------------------------------------------------------------
// Module 1: Renderer Host (InitPriority = -10, RenderLayer = 1000)
// Initializes BEFORE RmlUi (0), shuts down AFTER RmlUi (0), and ONLY submits
// renderer->render(view) inside beginFrame()/endFrame().
// -----------------------------------------------------------------------------

class RmlRendererModule final : public api::Module {
public:
    const char* name() const override { return "rml_renderer"; }

    void onInit() override {
        filament::Engine* engine = api::engine();
        if (engine == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: Filament engine unavailable.");
            return;
        }

        auto renderer = std::make_unique<FilamentRmlRenderInterface>(
            engine, api::width(), api::height());
        if (!renderer->Init()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlFilament: renderer initialization failed.");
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

// -----------------------------------------------------------------------------
// Module 2: Pre-beginFrame UI Frame Prep (InitPriority = 9000, RenderLayer = 999)
// Runs onUpdate() LAST (after keyboard, chat, selection, panel, and 3D HUDs)
// and strictly BEFORE filament::Renderer::beginFrame().
// -----------------------------------------------------------------------------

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
