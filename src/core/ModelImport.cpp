#include "core/ModelImport.hpp"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <exception>
#include <unordered_set>

namespace codextex {

std::vector<std::size_t> MatchingMaterials(const ImportedModel& model, std::size_t selected) {
    if (selected >= model.surfaces.size()) return {};
    const auto& src = model.surfaces[selected];
    std::vector<std::size_t> result{selected};
    if (src.baseColorMissing || !src.hasBaseColorImage || !src.editError.empty()) return result;
    // A single draw and bake share a sampler, cutoff and tint.
    for (std::size_t i = 0; i < model.surfaces.size(); ++i) {
        const auto& s = model.surfaces[i];
        if (i != selected && s.hasBaseColorImage && !s.baseColorMissing && s.editError.empty() &&
            s.appearance == src.appearance && s.baseColor.Width() == src.baseColor.Width() &&
            s.baseColor.Height() == src.baseColor.Height() && s.baseColor.Pixels() == src.baseColor.Pixels())
            result.push_back(i);
    }
    return result;
}

bool BuildEditingMesh(const ImportedModel& model, std::span<const std::size_t> group,
                      Mesh& mesh, std::string& error) {
    if (group.empty()) return false;
    std::size_t triangles = 0;
    for (auto i : group) {
        if (i >= model.surfaces.size() || !model.surfaces[i].editError.empty() ||
            model.surfaces[i].baseColorMissing ||
            model.surfaces[i].mesh.TriangleCount() > MaxImportedTriangles - triangles) {
            error = "The selected materials cannot be edited together.";
            return false;
        }
        triangles += model.surfaces[i].mesh.TriangleCount();
    }
    if (group.size() == 1) {
        mesh = model.surfaces[group.front()].mesh;
        return true;
    }
    std::vector<Vertex> vertices;
    vertices.reserve(triangles * 3);
    for (auto i : group) {
        const auto& v = model.surfaces[i].mesh.Vertices();
        vertices.insert(vertices.end(), v.begin(), v.end());
    }
    return mesh.AssignTriangles(model.sourcePath, std::move(vertices), error, true);
}

bool NeedsSaveAs(const std::filesystem::path& model, const std::filesystem::path& image) {
    if (image.empty()) return true;
    std::error_code ec;
    const auto relative = std::filesystem::relative(image, model.parent_path(), ec);
    return ec || relative.empty() || relative.is_absolute() || *relative.begin() == "..";
}

bool UpdateGroupImage(ImportedModel& model, std::span<const std::size_t> group,
                      const TextureImage& image, const std::filesystem::path& path) {
    if (image.Empty() || path.empty() || group.empty()) return false;
    std::unordered_set<std::string> keys;
    for (auto i : group) {
        if (i >= model.surfaces.size()) return false;
        keys.insert(model.surfaces[i].textureKey);
    }
    const auto key = TextureFileKey(path);
    const auto affected = [&keys](const ModelSurface& s) { return keys.contains(s.textureKey); };
    std::size_t remaining = MaxModelFileBytes;
    for (const auto& s : model.surfaces) {
        const auto bytes = (affected(s) ? image : s.baseColor).Pixels().size();
        if (bytes > remaining) return false;
        remaining -= bytes;
    }
    for (auto& s : model.surfaces) {
        if (!affected(s)) continue;
        s.baseColor = image;
        s.externalTexturePath = path;
        s.textureKey = key;
        s.hasBaseColorImage = true;
        s.baseColorMissing = false;
        RefreshSurfaceAlpha(s);
    }
    return true;
}

std::uint8_t VertexColorByte(double value) {
    return std::isfinite(value) ? static_cast<std::uint8_t>(std::clamp(value, 0.0, 1.0) * 255 + 0.5) : 255;
}

void MakeFallbackTexture(TextureImage& image) {
    const std::vector<std::uint8_t> white(1024 * 1024 * 4, 255);
    image.Assign(1024, 1024, white);
}

std::string TextureFileKey(const std::filesystem::path& path) {
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(path, ec);
    const auto utf8 = (ec ? path.lexically_normal() : canonical).generic_u8string();
    return "file:" + std::string(utf8.begin(), utf8.end());
}

void RefreshSurfaceAlpha(ModelSurface& s) {
    auto& mode = s.appearance.alphaMode;
    mode = s.authoredAlpha;
    if (s.inferAlpha || mode == MaterialAlphaMode::Blend) {
        // A GLB BLEND declaration can have entirely opaque texels. Keep its
        // authored mode for future replacements, even if editable right now.
        mode = s.appearance.baseColorFactor[3] < 1 ? MaterialAlphaMode::Blend : MaterialAlphaMode::Opaque;
        const auto& pixels = s.baseColor.Pixels();
        for (std::size_t i = 3; i < pixels.size() && mode != MaterialAlphaMode::Blend; i += 4) {
            if (pixels[i] == 255) continue;
            mode = s.inferAlpha && !pixels[i] ? MaterialAlphaMode::Mask : MaterialAlphaMode::Blend;
        }
    }
    s.editError = s.fixedRestriction;
    if (s.editError.empty() && mode == MaterialAlphaMode::Blend)
        s.editError = "Translucent materials are display-only; use an opaque or alpha-mask material for editing.";
}

std::string ValidateEditableSurface(const Mesh& mesh, const bool hasUvs,
                                    const MaterialAppearance& appearance) {
    if (!hasUvs) return "This material has no UV coordinates. Supply UVs in the source model.";
    if (appearance.alphaMode == MaterialAlphaMode::Blend)
        return "Translucent materials are display-only; use an opaque or alpha-mask material for editing.";
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(appearance.baseColorFactor[i]) || appearance.baseColorFactor[i] < 0.0001f)
            return "A zero Base Color factor prevents texture projection. Adjust the source material.";
    }
    for (const auto& v : mesh.Vertices()) {
        if (v.uv.x < -1.0e-5f || v.uv.x > 1.00001f ||
            v.uv.y < -1.0e-5f || v.uv.y > 1.00001f)
            return "Editing requires a single 0..1 UV atlas. Tiled and UDIM UVs are display-only.";
    }
    return {};
}

bool LoadModel(const std::filesystem::path& path, ImportedModel& model, std::string& error) {
    try {
        std::error_code fileError;
        const auto bytes = std::filesystem::file_size(path, fileError);
        if (fileError || bytes == 0 || bytes > MaxModelFileBytes) {
            error = "Model file is missing, empty, or exceeds the 512 MiB file limit.";
            return false;
        }
        auto extension = path.extension().wstring();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        ImportedModel candidate;
        if (extension == L".fbx") {
            if (!LoadFbxModel(path, candidate, error)) return false;
        } else if (extension == L".glb") {
            if (!LoadGlbModel(path, candidate, error)) return false;
        } else if (extension == L".obj") {
            ModelSurface surface;
            surface.name = "OBJ";
            surface.appearance.wrapU = surface.appearance.wrapV = TextureWrap::Clamp;
            if (!surface.mesh.LoadObj(path, error)) return false;
            if (!error.empty()) candidate.warnings.push_back(error);
            MakeFallbackTexture(surface.baseColor);
            candidate.surfaces.push_back(std::move(surface));
        } else {
            error = "Unsupported model format. Choose an OBJ, FBX, or GLB file.";
            return false;
        }
        if (candidate.surfaces.empty()) { error = "Model contains no mesh surfaces."; return false; }
        std::size_t triangles = 0;
        std::size_t textureBytes = 0;
        for (const auto& surface : candidate.surfaces) {
            triangles += surface.mesh.TriangleCount();
            textureBytes += surface.baseColor.Pixels().size();
            if (triangles > MaxImportedTriangles || textureBytes > 512ull * 1024 * 1024) {
                error = "Model exceeds the triangle or decoded texture memory limit.";
                return false;
            }
            if (!surface.mesh.UvOverlapCheckComplete())
                candidate.warnings.push_back("UV overlap analysis reached its budget; the overlap count is incomplete.");
        }
        candidate.sourcePath = path;
        model = std::move(candidate);
        error.clear();
        return true;
    } catch (const std::exception& e) {
        error = std::string("Could not import model: ") + e.what();
        return false;
    }
}

} // namespace codextex
