#include "app/Application.hpp"

#include <imgui.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <unordered_set>

namespace codextex {
namespace {
std::string Utf8Path(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

// ImGui samples UNORM bytes directly. Keep the preview small and independent
// of the active scene and of the session-file image preview.
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> Thumbnail(ID3D11Device* device, const TextureImage& image) {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (!device || image.Empty()) return view;
    D3D11_TEXTURE2D_DESC desc{};
    const UINT edge = std::max(image.Width(), image.Height());
    desc.Width = std::max(1u, image.Width() * 384u / edge);
    desc.Height = std::max(1u, image.Height() * 384u / edge);
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<std::uint8_t> pixels(desc.Width * desc.Height * 4);
    for (UINT y = 0; y < desc.Height; ++y) {
        const UINT sy = y * image.Height() / desc.Height;
        for (UINT x = 0; x < desc.Width; ++x) {
            const UINT sx = x * image.Width() / desc.Width;
            std::copy_n(image.Pixels().data() + (sy * image.Width() + sx) * 4, 4,
                        pixels.data() + (y * desc.Width + x) * 4);
        }
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    D3D11_SUBRESOURCE_DATA data{pixels.data(), desc.Width * 4, 0};
    if (SUCCEEDED(device->CreateTexture2D(&desc, &data, texture.GetAddressOf())))
        device->CreateShaderResourceView(texture.Get(), nullptr, view.GetAddressOf());
    return view;
}

bool IsPng(const std::filesystem::path& path) {
    auto extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return extension == L".png";
}
}

bool Application::BeginModelImport(const std::filesystem::path& path, const bool reference,
                                    const bool recent) {
    if (modelImportFuture_.valid() || pendingModel_) {
        SetStatus("Finish or cancel the current model import first.", true);
        return false;
    }
    importingReference_ = reference;
    importingRecent_ = recent;
    discardImport_ = false;
    pendingRecentSurfaceIndex_ = recent ? codexSettings_.recentSurfaceIndex : -1;
    pendingRecentSurfaceName_ = recent ? codexSettings_.recentSurfaceName : std::string{};
    pendingRecentGroup_ = recent ? codexSettings_.recentGroup : std::vector<std::string>{};
    pendingOverrideTexture_ = recent ? codexSettings_.recentTexturePath : std::filesystem::path{};
    try {
        modelImportFuture_ = std::async(std::launch::async, [path] {
            ModelImportResult result;
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            result.success = LoadModel(path, result.model, result.error);
            if (SUCCEEDED(com)) CoUninitialize();
            return result;
        });
    } catch (const std::exception& e) {
        SetStatus(std::string("Could not start model import: ") + e.what(), true);
        return false;
    }
    SetStatus("Loading model...");
    return true;
}

void Application::PollModelImport() {
    if (!modelImportFuture_.valid() ||
        modelImportFuture_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    ModelImportResult result;
    try { result = modelImportFuture_.get(); }
    catch (const std::exception& e) { result.error = e.what(); }
    if (discardImport_) { SetStatus("Model import canceled."); return; }
    if (!result.success) { SetStatus(result.error, true); return; }
    if (importingReference_) {
        std::string error;
        ReferenceAsset reference;
        reference.objPath = result.model.sourcePath;
        reference.model = std::move(result.model);
        referenceAssets_.reserve(referenceAssets_.size() + 1);
        if (!renderer_.AddReferenceModel(*reference.model, error)) { SetStatus(error, true); return; }
        referenceAssets_.push_back(std::move(reference));
        SetStatus("Reference model loaded.");
        return;
    }
    pendingModel_ = std::move(result.model);
    auto& model = *pendingModel_;
    const auto& surfaces = model.surfaces;
    std::size_t index = 0;
    for (std::size_t i = 0; i < surfaces.size(); ++i) {
        if (surfaces[i].editError.empty() && !surfaces[i].baseColorMissing) { index = i; break; }
    }
    if (importingRecent_) {
        const auto recent = static_cast<std::size_t>(pendingRecentSurfaceIndex_);
        if (recent < surfaces.size() && surfaces[recent].name == pendingRecentSurfaceName_) {
            index = recent;
            const bool combined = !pendingRecentGroup_.empty();
            std::vector<std::string> names;
            if (combined)
                for (auto i : MatchingMaterials(model, index)) names.push_back(surfaces[i].name);
            // A recent file can be the unchanged input of the first material.
            // Do not bind its independent siblings to that path until saved.
            if (!surfaces[index].baseColorMissing && pendingOverrideTexture_ == surfaces[index].externalTexturePath)
                pendingOverrideTexture_.clear();
            if (names == pendingRecentGroup_ &&
                ActivateModelSurface(index, &model, pendingOverrideTexture_, combined)) {
                pendingModel_.reset();
                return;
            }
        }
    } else if (surfaces.size() == 1 && surfaces[0].editError.empty() && !surfaces[0].baseColorMissing &&
               ActivateModelSurface(0, &model)) {
        pendingModel_.reset();
        return;
    }
    SelectImportMaterial(model, index);
    if (importingRecent_) materialMessage_ = Tr("Check the saved material and PNG before continuing.");
    openImportPopup_ = true;
}

void Application::ResetMeshSelection() {
    hiddenFaces_.assign(mesh_.TriangleCount(), 0);
    selectedFaces_.assign(mesh_.TriangleCount(), 0);
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetSelectedFaces(selectedFaces_);
    hiddenHistory_.clear();
    renderer_.SetLocalSideFilter(LocalSideFilter::Both);
    camera_.yaw = 0.0f;
    camera_.pitch = 0.15f;
    camera_.fovDegrees = 45.0f;
    FitCamera();
}

bool Application::ActivateModelSurface(const std::size_t index, ImportedModel* replacement,
                                       const std::filesystem::path& overrideTexture, const bool combine) {
    ImportedModel* model = replacement ? replacement : (importedModel_ ? &*importedModel_ : nullptr);
    if (!model || index >= model->surfaces.size()) return false;
    auto fail = [&](const std::string& message) {
        materialMessage_ = LocalizedMessage(message);
        SetStatus(message, true);
        return false;
    };
    if (textureHistory_.IsDirty() && !CanClose()) return false;
    const bool replacingImage = !replacement && !overrideTexture.empty() && selectedModelSurface_ == index;
    auto group = replacingImage ? editingGroup_ :
        (combine ? MatchingMaterials(*model, index) : std::vector<std::size_t>{index});
    if (combine && group.size() < 2) return fail("The selected materials cannot be edited together.");
    std::string error;
    const auto& surface = model->surfaces[index];
    // Stage only the bindings affected by an override. A failed upload or
    // invalid replacement must leave the current material and GPU scene intact.
    std::vector<std::pair<std::size_t, ModelSurface>> backup;
    if (!overrideTexture.empty()) {
        TextureImage image;
        if (!image.LoadPng(overrideTexture, error)) return fail(error);
        std::unordered_set<std::string> keys;
        for (auto i : group) keys.insert(model->surfaces[i].textureKey);
        for (std::size_t i = 0; i < model->surfaces.size(); ++i) {
            auto& s = model->surfaces[i];
            if (!keys.contains(s.textureKey)) continue;
            auto& prev = backup.emplace_back(i, ModelSurface{}).second;
            prev.baseColor = std::move(s.baseColor);
            prev.textureKey = s.textureKey;
            prev.externalTexturePath = s.externalTexturePath;
            prev.hasBaseColorImage = s.hasBaseColorImage;
            prev.baseColorMissing = s.baseColorMissing;
        }
        if (!UpdateGroupImage(*model, group, image, overrideTexture))
            error = "The replacement exceeds the texture memory limit.";
    }
    Mesh mesh;
    if (error.empty() && !surface.editError.empty()) error = surface.editError;
    if (error.empty() && surface.baseColorMissing) error = "Choose a Base Color PNG to replace the missing image.";
    for (auto i : group) {
        if (error.empty() && model->surfaces[i].appearance != surface.appearance)
            error = "The selected materials cannot be edited together.";
    }
    if (!error.empty() || !BuildEditingMesh(*model, group, mesh, error) ||
        !renderer_.SetImportedModel(*model, index, surface.baseColor, error, &mesh, group)) {
        for (auto& [i, prev] : backup) {
            auto& s = model->surfaces[i];
            s.baseColor = std::move(prev.baseColor);
            s.textureKey = std::move(prev.textureKey);
            s.externalTexturePath = std::move(prev.externalTexturePath);
            s.hasBaseColorImage = prev.hasBaseColorImage;
            s.baseColorMissing = prev.baseColorMissing;
            RefreshSurfaceAlpha(s);
        }
        return fail(error);
    }
    ClearProjectionTabs();
    mesh_ = std::move(mesh);
    sourceTexture_ = surface.baseColor;
    texturePath_ = IsPng(surface.externalTexturePath) ? surface.externalTexturePath : std::filesystem::path{};
    confirmTexturePath_ = combine || NeedsSaveAs(model->sourcePath, texturePath_);
    if (replacement) importedModel_ = std::move(*replacement);
    selectedModelSurface_ = index;
    editingGroup_ = std::move(group);
    meshLoaded_ = textureLoaded_ = true;
    mainOriginalTexturePreview_ = showVertexColors_ = showUvOverlaps_ = false;
    textureHistory_.Clear();
    ++textureRevision_;
    if (replacingImage) {
        renderer_.SetHiddenFaces(hiddenFaces_);
        renderer_.SetSelectedFaces(selectedFaces_);
    } else ResetMeshSelection();
    SetStatus("Model and Base Color loaded.");
    RememberRecentPrimaryAssets();
    return true;
}

void Application::SelectImportMaterial(const ImportedModel& model, std::size_t index) {
    pendingModelSurface_ = index;
    pendingOverrideTexture_.clear();
    materialMessage_.clear();
    matchingMaterials_ = MatchingMaterials(model, index);
    combineMaterials_ = false;
    materialPreview_.Reset();
    const auto& surface = model.surfaces[index];
    if (!surface.baseColorMissing) materialPreview_ = Thumbnail(renderer_.Device(), surface.baseColor);
}

void Application::DrawModelImport() {
    if (modelImportFuture_.valid()) {
        ImGui::TextUnformatted(Tr(discardImport_ ? "Finishing canceled import..." : "Loading model..."));
        if (!discardImport_) {
            ImGui::SameLine();
            if (ImGui::SmallButton(Tr("Cancel import"))) discardImport_ = true;
        }
    }
    if (importedModel_ && !activeProjectionId_) {
        const auto& model = *importedModel_;
        const auto& surface = model.surfaces[selectedModelSurface_];
        ImGui::SeparatorText(Tr("Editing material"));
        if (model.staticPose) ImGui::TextDisabled("%s", Tr("Static pose"));
        for (auto i : editingGroup_) ImGui::TextWrapped("%s", model.surfaces[i].name.c_str());
        if (model.surfaces.size() > 1) {
            ImGui::BeginDisabled(modelImportFuture_.valid() || pendingModel_.has_value());
            if (ImGui::Button(Tr("Change materials..."), {-1, 0})) {
                SelectImportMaterial(model, selectedModelSurface_);
                combineMaterials_ = editingGroup_.size() > 1;
                openImportPopup_ = true;
            }
            ImGui::EndDisabled();
        }
        if (editingGroup_.size() > 1 || std::count_if(model.surfaces.begin(), model.surfaces.end(),
            [&](const auto& s) { return s.textureKey == surface.textureKey; }) > 1)
            ImGui::TextWrapped("%s", Tr("This texture is shared by multiple materials."));
        if (confirmTexturePath_) ImGui::TextWrapped("%s", Tr("Choose a PNG destination on first save."));
        if (!texturePath_.empty()) {
            ImGui::TextDisabled("%s", Tr("PNG path"));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", Utf8Path(texturePath_).c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton(Tr("Copy path"))) ImGui::SetClipboardText(Utf8Path(texturePath_).c_str());
            ImGui::TextWrapped("%s", Utf8Path(texturePath_).c_str());
        }
        if (std::any_of(editingGroup_.begin(), editingGroup_.end(),
                [&](auto i) { return model.surfaces[i].hasVertexColors; }))
            ImGui::Checkbox(Tr("View vertex colors"), &showVertexColors_);
        if (!model.warnings.empty()) {
            ImGui::Text(Tr("Import warnings: %zu"), model.warnings.size());
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(500 * dpiScale_);
                for (const auto& warning : model.warnings)
                    ImGui::TextUnformatted(LocalizedMessage(warning).c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
        }
    }
    const auto popup = WindowLabel("Choose editing material", "ModelImportPopup");
    if (openImportPopup_) { ImGui::OpenPopup(popup.c_str()); openImportPopup_ = false; }
    const auto area = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowBgAlpha(1.0f);
    ImGui::SetNextWindowSize({std::min(710 * dpiScale_, area.x * 0.94f),
                              std::min(492 * dpiScale_, area.y * 0.93f)}, ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal(popup.c_str(), nullptr, ImGuiWindowFlags_NoSavedSettings)) {
        if (pendingModel_) DrawMaterialPicker(*pendingModel_);
        else if (importedModel_) DrawMaterialPicker(*importedModel_);
        else ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void Application::DrawMaterialPicker(ImportedModel& model) {
    if (refreshPreview_) {
        SelectImportMaterial(model, pendingModelSurface_);
        refreshPreview_ = false;
    }
    const bool opening = pendingModel_.has_value();
    const auto ready = [](const ModelSurface& s) { return !s.baseColorMissing && s.editError.empty(); };
    const auto count = std::count_if(model.surfaces.begin(), model.surfaces.end(), ready);
    const ImVec4 good{0.46f,0.88f,0.69f,1}, attention{1,0.73f,0.37f,1};
    ImGui::TextUnformatted(Utf8Path(model.sourcePath.filename()).c_str());
    ImGui::SameLine();
    ImGui::TextColored(count ? good : attention, Tr("%zu of %zu editable"),
                       static_cast<std::size_t>(count), model.surfaces.size());
    if (model.staticPose) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", Tr("Static pose"));
    }
    ImGui::Separator();
    const auto available = ImGui::GetContentRegionAvail();
    const float body = std::max(120 * dpiScale_, available.y - ImGui::GetFrameHeightWithSpacing() * 2);
    const auto& style = ImGui::GetStyle();
    ImGui::BeginChild("MaterialList", {available.x * 0.43f, body}, ImGuiChildFlags_Borders);
    const float row = ImGui::GetTextLineHeight() * 2 + style.ItemSpacing.y + style.FramePadding.y * 2;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(model.surfaces.size()), row + style.ItemSpacing.y);
    while (clipper.Step()) {
        for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
            const std::size_t i = static_cast<std::size_t>(n);
            const auto& s = model.surfaces[i];
            ImGui::PushID(n);
            const auto p = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##material", i == pendingModelSurface_, 0, {0,row}) && i != pendingModelSurface_)
                SelectImportMaterial(model, i);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) ImGui::SetTooltip("%s", s.name.c_str());
            const auto after = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos({p.x + style.FramePadding.x, p.y + style.FramePadding.y});
            ImGui::TextUnformatted(s.name.c_str());
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + style.FramePadding.x);
            ImGui::TextColored(ready(s) ? good : attention, "%s", Tr(s.baseColorMissing ?
                "Needs PNG" : ready(s) ? "Editable" : "Display only"));
            ImGui::SameLine();
            ImGui::TextDisabled("%u x %u", s.baseColor.Width(), s.baseColor.Height());
            ImGui::SetCursorScreenPos(after);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("MaterialDetail", {0,body});
    const auto& s = model.surfaces[pendingModelSurface_];
    if (materialPreview_) {
        const float width = ImGui::GetContentRegionAvail().x;
        const float scale = std::min(width / s.baseColor.Width(), body * 0.39f / s.baseColor.Height());
        const ImVec2 size{scale * s.baseColor.Width(), scale * s.baseColor.Height()};
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - size.x) * 0.5f);
        ImGui::Image(reinterpret_cast<ImTextureID>(materialPreview_.Get()), size);
    }
    ImGui::Text(Tr("Triangles: %zu"), s.mesh.TriangleCount());
    if (s.hasVertexColors) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", Tr("Vertex colors"));
    }
    if (s.mesh.UvOverlapCount())
        ImGui::TextColored(attention, Tr("Warning: %zu overlapping UV pair(s)"), s.mesh.UvOverlapCount());
    if (!s.mesh.UvOverlapCheckComplete())
        ImGui::TextWrapped("%s", Tr("UV overlap analysis is incomplete for this model."));
    if (s.baseColorMissing)
        ImGui::TextWrapped("%s", Tr("Choose a Base Color PNG to replace the missing image."));
    else if (!s.externalTexturePath.empty())
        ImGui::TextWrapped("%s", Utf8Path(s.externalTexturePath).c_str());
    else ImGui::TextDisabled("%s", Tr(s.hasBaseColorImage ? "Embedded image" : "White base color"));
    if (!s.editError.empty()) ImGui::TextWrapped("%s", LocalizedMessage(s.editError).c_str());
    if (opening || s.baseColorMissing) {
        if (ImGui::SmallButton(Tr("Choose Base Color PNG"))) {
            const auto path = OpenFileDialog("Open Base Color PNG", L"PNG image (*.png)\0*.png\0\0");
            if (!path.empty()) {
                if (!opening) pendingOverrideTexture_ = path;
                else {
                    TextureImage image;
                    std::string error;
                    if (!image.LoadPng(path, error)) materialMessage_ = LocalizedMessage(error);
                    else if (!UpdateGroupImage(model, {&pendingModelSurface_, 1}, image, path))
                        materialMessage_ = Tr("The replacement exceeds the texture memory limit.");
                    else refreshPreview_ = true;
                }
            }
        }
        if (!pendingOverrideTexture_.empty()) ImGui::TextWrapped("%s", Utf8Path(pendingOverrideTexture_).c_str());
    }
    if (matchingMaterials_.size() > 1) {
        ImGui::Separator();
        ImGui::Checkbox(Tr("Edit matching materials together"), &combineMaterials_);
        ImGui::TextWrapped("%s", Tr("Matching pixels and material settings. Saves one PNG."));
        for (auto i : matchingMaterials_) ImGui::BulletText("%s", model.surfaces[i].name.c_str());
    }
    if (combineMaterials_ || NeedsSaveAs(model.sourcePath, s.externalTexturePath) || !IsPng(s.externalTexturePath))
        ImGui::TextWrapped("%s", Tr("Choose a PNG destination on first save."));
    ImGui::EndChild();

    const bool unchanged = !opening && pendingOverrideTexture_.empty() &&
        pendingModelSurface_ == selectedModelSurface_ && combineMaterials_ == (editingGroup_.size() > 1);
    if (!materialMessage_.empty()) {
        ImGui::TextColored(attention, "%s", materialMessage_.c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", materialMessage_.c_str());
    }
    else if (!unchanged && !projectionTabs_.empty()) ImGui::TextColored(attention, "%s", Tr("Changing materials closes projection tabs."));
    else ImGui::Dummy({0,ImGui::GetTextLineHeight()});
    const float buttonWidth = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * 0.5f;
    const bool cancel = ImGui::Button(Tr("Cancel"), {buttonWidth,0}) || ImGui::IsKeyPressed(ImGuiKey_Escape);
    ImGui::SameLine();
    ImGui::BeginDisabled(!s.editError.empty() || (s.baseColorMissing && pendingOverrideTexture_.empty()) || refreshPreview_);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f,0.38f,0.55f,1));
    const bool use = ImGui::Button(Tr(combineMaterials_ ? "Edit together" : "Use material"), {buttonWidth,0});
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    if (cancel || (use && (unchanged || ActivateModelSurface(pendingModelSurface_, opening ? &model : nullptr,
                                                             pendingOverrideTexture_, combineMaterials_)))) {
        pendingModel_.reset();
        refreshPreview_ = false;
        pendingOverrideTexture_.clear();
        ImGui::CloseCurrentPopup();
    }
}

} // namespace codextex
