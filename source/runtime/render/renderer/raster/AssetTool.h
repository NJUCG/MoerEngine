#pragma once

#include "RasterTexture.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraphUpload.h"
#include "rhi/RHICommand.h"
#include "rhi/RHIResource.h"
#include <config/ConfigManager.h>
#include <shader/ShaderResourceManager.h>
#include <stb_image.h>

namespace Moer::Render::Raster {
struct Tex2DTag {};
struct TexCubeTag {};


struct TexConfig {

    EPixelFormat       format;
    ETextureUsageFlags usage;
    uint32             mip_cnt    = 1;

    std::string asset_path_relative;
    bool        is_asset           = false;
    bool        b_output_size      = false;

    // 资源纹理配置
    static TexConfig Asset(const std::string& path) {
        TexConfig cfg;
        cfg.asset_path_relative = path;
        cfg.is_asset            = true;
        return cfg;
    }

    // 瞬时纹理配置
    static TexConfig Default(EPixelFormat pf) {
        TexConfig cfg;
        cfg.format = pf;
        return cfg;
    }

    //设定Mip层级数量
    TexConfig& Mips(uint32 m) {
        mip_cnt = m;
        return *this;
    }

    TexConfig& Format(EPixelFormat pf) {
        format = pf;
        return *this;
    }

    TexConfig& Usage(ETextureUsageFlags u) {
        usage = u;
        return *this;
    }

    TexConfig& OutputSize(bool b = true) {
        b_output_size = b;
        return *this;
    }

};

class AssetTool {
public:
    template<typename Tag>
        requires(std::is_same_v<Tag, Tex2DTag>)
    static void LoadTexture(
        RenderDevice&          device,
        CommandList&           cmd_list,
        TextureRef&            out_tex,
        const TexConfig&       cfg,
        const std::string_view name = "defaultname"
    ) {

        std::string filepath =
            (ConfigManager::GetInstance().GetEditorResourcePath() / "textures" / cfg.asset_path_relative)
                .string();

        int    width, height;
        ubyte* data = LoadImageData(filepath, width, height);

        if (!data)
            return;

        out_tex = device.CreateTexture(name, Extent2D(width, height), cfg.format, cfg.usage, cfg.mip_cnt);

        UploadTextureData(cmd_list, out_tex, data, width, height, name.data());

        LOG_DEBUG("Load 2D Texture: {}, size ({}, {}) from \"{}\"", name, width, height, filepath);
    }

    template<typename Tag>
        requires(std::is_same_v<Tag, TexCubeTag>)
    static void LoadTexture(
        RenderDevice&          device,
        CommandList&           cmd_list,
        TextureRef&            out_tex,
        const TexConfig&       cfg,
        const std::string_view name = "defaultname"
    ) {

        const std::array<std::string, 6> skybox_faces = {
            "posx.jpg", "negx.jpg", "posy.jpg", "negy.jpg", "posz.jpg", "negz.jpg"
        };

        TextureView skybox_view;

        for (size_t i = 0; i < skybox_faces.size(); ++i) {
            std::string filepath = (ConfigManager::GetInstance().GetEditorResourcePath() / "textures" /
                                    cfg.asset_path_relative / skybox_faces[i])
                                       .string();

            int    width, height;
            ubyte* data = LoadImageData(filepath, width, height);

            if (!data)
                return;

            if (i == 0) {
                out_tex     = device.CreateCubeMap(name, Extent2D(width, height), cfg.format, cfg.usage);
                skybox_view = TextureView(out_tex);
            }

            UploadTextureData(
                cmd_list, skybox_view.Slice(i), data, width, height, std::format("Skybox Cubemap #{}", i)
            );

            LOG_DEBUG(
                "Load CubeMap Texture: {}_{}, size ({}, {}) from \"{}\"",
                name,
                skybox_faces[i],
                width,
                height,
                filepath
            );
        }
    }

    static void CreateRasterResource(
        RasterTexture&   target,
        RenderDevice&    device,
        std::string_view name,
        const uint2&     size,
        const TexConfig& cfg
    ) {
        if (!cfg.is_asset) {
            target.tex = device.CreateTexture(name, Extent2D(size.x, size.y), cfg.format, cfg.usage, cfg.mip_cnt);
        }
    }

private:
    static void UploadTextureData(
        CommandList&       cmd_list,
        TextureView        target,
        ubyte*             data,
        int                width,
        int                height,
        const std::string& debug_name
    ) {
        RecordNewGraphicsTextureUpload(
            cmd_list,
            std::span<const Moer::byte>((const Moer::byte*)data, width * height * 4),
            target,
            debug_name
        );
        cmd_list.AddCallback([data]() {
            stbi_image_free(data);
        });
    }

    static ubyte* LoadImageData(const std::string& path, int& width, int& height) {
        FILE* file = std::fopen(path.c_str(), "rb");

        if (!file) {
            LOG_ERROR("Failed to load texture file: {}", path);
            return nullptr;
        }

        int    channels;
        ubyte* data = stbi_load_from_file(file, &width, &height, &channels, 4);

        if (!data) {
            LOG_ERROR("Failed to decode texture data: {}", path);
            fclose(file);
            return nullptr;
        }

        fclose(file);
        return data;
    }
};
} // namespace Moer::Render::Raster
