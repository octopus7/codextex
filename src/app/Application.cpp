#include "app/Application.hpp"
#include "app/KeyboardShortcuts.hpp"
#include "core/GenerationArchive.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <commdlg.h>
#include <ShlObj.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <numbers>
#include <optional>
#include <sstream>
#include <system_error>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam);

namespace codextex {
namespace {

constexpr wchar_t kWindowClass[] = L"CodexTexWindow";
constexpr std::uint32_t kOfflineCaptureSize = 1024;
std::string Narrow(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::wstring Wide(const std::string_view utf8) {
    if (utf8.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                            static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                        static_cast<int>(utf8.size()), result.data(), length);
    return result;
}

std::filesystem::path ExecutableDirectory() {
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                            static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    return std::filesystem::path(path.data()).parent_path();
}

std::filesystem::path GenerationArchiveDirectory() {
    PWSTR localAppData = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE,
                                    nullptr, &localAppData)) || localAppData == nullptr) {
        return {};
    }
    const std::filesystem::path result =
        std::filesystem::path(localAppData) / L"CodexTex" / L"Generations";
    CoTaskMemFree(localAppData);
    return result;
}

std::string FileSizeLabel(const std::uintmax_t bytes) {
    constexpr double kib = 1024.0;
    constexpr double mib = kib * 1024.0;
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(bytes >= static_cast<std::uintmax_t>(mib) ? 1 : 0);
    if (bytes >= static_cast<std::uintmax_t>(mib)) stream << bytes / mib << " MiB";
    else if (bytes >= 1024) stream << bytes / kib << " KiB";
    else stream << bytes << " B";
    return stream.str();
}

std::string PromptExcerpt(const std::string_view prompt) {
    constexpr std::size_t kMaximumCharacters = 48;
    std::string excerpt;
    const char* cursor = prompt.data();
    const char* const end = prompt.data() + prompt.size();
    std::size_t count = 0;
    bool previousWasSpace = false;
    while (cursor < end && count < kMaximumCharacters) {
        unsigned int codepoint = 0;
        const int length = ImTextCharFromUtf8(&codepoint, cursor, end);
        if (length <= 0) break;
        const bool whitespace = codepoint == ' ' || codepoint == '\t' ||
                                codepoint == '\r' || codepoint == '\n';
        if (whitespace) {
            if (!previousWasSpace && !excerpt.empty()) excerpt.push_back(' ');
        } else {
            excerpt.append(cursor, static_cast<std::size_t>(length));
        }
        previousWasSpace = whitespace;
        cursor += length;
        ++count;
    }
    while (!excerpt.empty() && excerpt.back() == ' ') excerpt.pop_back();
    if (cursor < end) excerpt += "...";
    return excerpt;
}

bool IsInsideDirectory(const std::filesystem::path& root,
                       const std::filesystem::path& candidate) {
    std::error_code error;
    const auto canonicalRoot = std::filesystem::weakly_canonical(root, error);
    if (error) return false;
    const auto canonicalCandidate = std::filesystem::weakly_canonical(candidate, error);
    if (error) return false;
    const auto relative = canonicalCandidate.lexically_relative(canonicalRoot);
    if (relative.empty() || relative.is_absolute()) return false;
    const auto first = relative.begin();
    return first != relative.end() && *first != L"..";
}

struct SquareCropFrame {
    Vec2 origin;
    float side{};

    [[nodiscard]] bool Contains(const Vec2& point) const noexcept {
        return point.x >= origin.x && point.y >= origin.y &&
               point.x <= origin.x + side && point.y <= origin.y + side;
    }
};

SquareCropFrame CenteredSquare(const Vec2& size) {
    const float side = std::max(std::min(size.x, size.y), 1.0f);
    return {{(size.x - side) * 0.5f, (size.y - side) * 0.5f}, side};
}

CameraState CameraForSquareCrop(CameraState camera, const std::uint32_t viewportWidth,
                                const std::uint32_t viewportHeight) {
    if (viewportWidth != 0 && viewportHeight > viewportWidth) {
        const float aspect = static_cast<float>(viewportWidth) / viewportHeight;
        const float halfFov = camera.fovDegrees * std::numbers::pi_v<float> / 360.0f;
        camera.fovDegrees = 2.0f * std::atan(std::tan(halfFov) * aspect) *
                            180.0f / std::numbers::pi_v<float>;
    }
    return camera;
}

float Dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x};
}

Vec3 Normalize(const Vec3& value) {
    const float length = std::sqrt(Dot(value, value));
    if (length < 1.0e-6f) return {1, 0, 0};
    return {value.x / length, value.y / length, value.z / length};
}

const CodexModelInfo* FindModel(const std::vector<CodexModelInfo>& models,
                                const std::string& id) {
    const auto found = std::ranges::find(models, id, &CodexModelInfo::id);
    return found == models.end() ? nullptr : &*found;
}

bool SupportsEffort(const CodexModelInfo& model, const std::string& effort) {
    return std::ranges::any_of(model.supportedReasoningEfforts,
        [&effort](const CodexReasoningOption& option) { return option.value == effort; });
}

void HelpIcon(const char* id, const char* help) {
    ImGui::PushID(id);
    const float side = ImGui::GetFrameHeight();
    const ImVec2 position = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##Help", ImVec2(side, side));
    const bool hovered = ImGui::IsItemHovered();
    const ImU32 color = ImGui::GetColorU32(hovered ? ImGuiCol_Text : ImGuiCol_TextDisabled);
    const ImVec2 center(position.x + side * 0.5f, position.y + side * 0.5f);
    ImGui::GetWindowDrawList()->AddCircle(center, side * 0.34f, color, 20, 1.5f);
    const ImVec2 textSize = ImGui::CalcTextSize("i");
    ImGui::GetWindowDrawList()->AddText(
        ImVec2(center.x - textSize.x * 0.5f, center.y - textSize.y * 0.5f), color, "i");
    if (hovered) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(help);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::PopID();
}

void SectionHeaderWithHelp(const char* id, const char* title, const char* help) {
    ImGui::Separator();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(title);
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    HelpIcon(id, help);
}

bool ShortcutModeRadio(const char* id, const char* shortcut, const char* label,
                       const bool selected, const bool enabled, const float dpiScale) {
    ImGui::PushID(id);
    ImGui::BeginDisabled(!enabled);
    bool activated = ImGui::RadioButton("##Mode", selected);
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);

    const float badgeSide = ImGui::GetFrameHeight() * 0.78f;
    ImVec2 badgeMin = ImGui::GetCursorScreenPos();
    badgeMin.y += (ImGui::GetFrameHeight() - badgeSide) * 0.5f;
    ImGui::SetCursorScreenPos(badgeMin);
    ImGui::InvisibleButton("##Shortcut", {badgeSide, badgeSide});
    activated = activated || ImGui::IsItemClicked();
    const ImVec2 badgeMax{badgeMin.x + badgeSide, badgeMin.y + badgeSide};
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const int badgeAlpha = enabled ? 255 : 115;
    draw->AddRectFilled(badgeMin, badgeMax, IM_COL32(255, 255, 255, badgeAlpha),
                        4.0f * dpiScale);
    const ImVec2 numberSize = ImGui::CalcTextSize(shortcut);
    draw->AddText({badgeMin.x + (badgeSide - numberSize.x) * 0.5f,
                   badgeMin.y + (badgeSide - numberSize.y) * 0.5f},
                  IM_COL32(0, 0, 0, badgeAlpha), shortcut);

    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::EndDisabled();
    ImGui::PopID();
    return enabled && activated;
}

bool LoadUiFont(ImGuiIO& io, const float dpiScale, const UiLanguage language) {
    std::array<wchar_t, MAX_PATH> windowsDirectory{};
    const UINT length = GetWindowsDirectoryW(windowsDirectory.data(),
                                             static_cast<UINT>(windowsDirectory.size()));
    if (length == 0 || length >= windowsDirectory.size()) return false;

    const std::filesystem::path fontsDirectory =
        std::filesystem::path(windowsDirectory.data()) / L"Fonts";
    constexpr std::array<const wchar_t*, 3> englishCandidates{
        L"segoeui.ttf", L"arial.ttf", L"tahoma.ttf"};
    constexpr std::array<const wchar_t*, 3> japaneseCandidates{
        L"YuGothM.ttc", L"meiryo.ttc", L"msgothic.ttc"};
    constexpr std::array<const wchar_t*, 3> koreanCandidates{
        L"malgun.ttf", L"malgunsl.ttf", L"gulim.ttc"};
    const auto addFirstAvailable = [&](const auto& candidates, const ImWchar* ranges,
                                       const bool merge) -> ImFont* {
        for (const wchar_t* filename : candidates) {
            const std::filesystem::path fontPath = fontsDirectory / filename;
            std::error_code fileError;
            if (!std::filesystem::is_regular_file(fontPath, fileError)) continue;
            const std::string utf8Path = Narrow(fontPath);
            ImFontConfig config{};
            config.MergeMode = merge;
            config.PixelSnapH = true;
            if (ImFont* font = io.Fonts->AddFontFromFileTTF(
                    utf8Path.c_str(), 17.0f * dpiScale, &config, ranges)) {
                return font;
            }
        }
        return nullptr;
    };

    ImFont* base = addFirstAvailable(englishCandidates, io.Fonts->GetGlyphRangesDefault(), false);
    if (!base) {
        ImFontConfig fallbackConfig{};
        fallbackConfig.SizePixels = 17.0f * dpiScale;
        base = io.Fonts->AddFontDefault(&fallbackConfig);
    }
    io.FontDefault = base;

    // Both CJK fonts stay in the atlas so the Language submenu can always show
    // 日本語 and 한국어 in their native scripts, regardless of the active UI language.
    bool japaneseLoaded = false;
    bool koreanLoaded = false;
    const auto addJapanese = [&] {
        japaneseLoaded = addFirstAvailable(japaneseCandidates,
                                            io.Fonts->GetGlyphRangesJapanese(), true) != nullptr;
    };
    const auto addKorean = [&] {
        koreanLoaded = addFirstAvailable(koreanCandidates,
                                          io.Fonts->GetGlyphRangesKorean(), true) != nullptr;
    };
    if (language == UiLanguage::Korean) {
        addKorean();
        addJapanese();
    } else {
        addJapanese();
        addKorean();
    }
    return base != nullptr && japaneseLoaded && koreanLoaded;
}

} // namespace

bool Application::Initialize(HINSTANCE instance, const int showCommand, std::string& error) {
    instance_ = instance;
    const POINT primaryPoint{};
    dpiScale_ = std::clamp(ImGui_ImplWin32_GetDpiScaleForMonitor(
                               MonitorFromPoint(primaryPoint, MONITOR_DEFAULTTOPRIMARY)),
                           1.0f, 4.0f);
    WNDCLASSEXW windowClass{sizeof(WNDCLASSEXW)};
    windowClass.style = CS_CLASSDC;
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass)) {
        error = "Could not register the CodexTex window class.";
        return false;
    }
    const int initialWidth = static_cast<int>(std::lround(1500.0f * dpiScale_));
    const int initialHeight = static_cast<int>(std::lround(900.0f * dpiScale_));
    window_ = CreateWindowExW(0, kWindowClass, L"CodexTex", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, initialWidth, initialHeight,
                              nullptr, nullptr, instance, this);
    if (!window_) {
        error = "Could not create the CodexTex window.";
        return false;
    }
    if (!renderer_.Initialize(window_, error)) {
        return false;
    }
    renderer_.SetViewportBackgroundColor(viewportBackgroundColor_);

    const auto executableDirectory = ExecutableDirectory();
    settingsPath_ = executableDirectory.empty()
        ? std::filesystem::path{}
        : executableDirectory / L"CodexTex.settings.json";
    std::string settingsError;
    const bool settingsReadable = !settingsPath_.empty() &&
        LoadCodexRequestSettings(settingsPath_, codexSettings_,
                                 settingsLoadedFromDisk_, settingsError);
    persistedSettings_ = codexSettings_;
    if (!settingsReadable) {
        uiLanguage_ = UiLanguage::English;
        settingsMessage_ = settingsError.empty()
            ? "Could not locate the executable directory for Codex settings."
            : settingsError;
    } else {
        uiLanguage_ = ResolveUiLanguage(codexSettings_.language, settingsLoadedFromDisk_,
                                        DetectSystemUiLanguage());
    }
    codexSettings_.language = std::string(UiLanguageCode(uiLanguage_));

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_DockingEnable;
    dpiScale_ = std::clamp(ImGui_ImplWin32_GetDpiScaleForHwnd(window_), 1.0f, 4.0f);
    const bool uiFontLoaded = LoadUiFont(io, dpiScale_, uiLanguage_);
    ImGui::StyleColorsDark();
    ImGui::GetStyle().WindowRounding = 4.0f;
    ImGui::GetStyle().ScaleAllSizes(dpiScale_);
    ImGui_ImplWin32_Init(window_);
    ImGui_ImplDX11_Init(renderer_.Device(), renderer_.Context());
    imguiBackendsInitialized_ = true;

    sessionDirectory_ = CreateSessionDirectory();
    std::error_code directoryError;
    std::filesystem::create_directories(sessionDirectory_, directoryError);
    imageGenLogPath_ = executableDirectory.empty()
        ? std::filesystem::path{}
        : executableDirectory / L"CodexTex-ImageGen.log";
    generationArchiveDirectory_ = GenerationArchiveDirectory();
    const bool diagnosticLogReady = !imageGenLogPath_.empty() &&
        codex_.EnableDiagnosticLog(imageGenLogPath_);
    codex_.Start(sessionDirectory_);
    NormalizeCodexSettings();
    if (!diagnosticLogReady) {
        SetStatus("Could not create CodexTex-ImageGen.log beside the executable.", true);
    } else if (!uiFontLoaded) {
        SetStatus("A Windows UI font could not be loaded; localized text may not render.", true);
    }

    ShowWindow(window_, showCommand);
    UpdateWindow(window_);
    return true;
}

int Application::Run() {
    MSG message{};
    while (message.message != WM_QUIT) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (message.message == WM_QUIT) break;

        HandleCodexEvents();
        if (uiFontReloadPending_) ReloadUiFont();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        DrawUi();
        ImGui::Render();
        constexpr float clear[4]{0.035f, 0.038f, 0.045f, 1.0f};
        renderer_.BeginUiFrame(clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        renderer_.Present();
    }
    return static_cast<int>(message.wParam);
}

void Application::Shutdown() {
    codex_.Stop();
    if (ImGui::GetCurrentContext()) {
        imguiBackendsInitialized_ = false;
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    renderer_.Shutdown();
    if (window_) {
        DestroyWindow(window_);
        window_ = nullptr;
    }
    UnregisterClassW(kWindowClass, instance_);

    std::error_code error;
    const auto temp = std::filesystem::temp_directory_path(error);
    if (!error && !projectionTabs_.HasRecoveryFiles() && sessionDirectory_.parent_path() == temp &&
        sessionDirectory_.filename().wstring().starts_with(L"CodexTex-")) {
        std::filesystem::remove_all(sessionDirectory_, error);
    }
}

bool Application::CanClose() {
    if (!textureHistory_.IsDirty()) return true;
    const std::wstring prompt = Wide(Tr("Save the modified PNG texture before closing?"));
    const int choice = MessageBoxW(window_, prompt.c_str(),
                                   L"CodexTex", MB_ICONQUESTION | MB_YESNOCANCEL);
    if (choice == IDCANCEL) return false;
    if (choice == IDYES) return SaveTexture(false);
    return true;
}

LRESULT CALLBACK Application::WindowProcedure(HWND window, const UINT message, const WPARAM wParam,
                                               const LPARAM lParam) {
    Application* app = reinterpret_cast<Application*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<Application*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (message == WM_DPICHANGED && app) {
        if (ImGui::GetCurrentContext()) {
            ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam);
        }
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(window, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        app->ApplyDpiScale(static_cast<float>(HIWORD(wParam)) / 96.0f);
        return 0;
    }
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam)) {
        return TRUE;
    }
    switch (message) {
    case WM_SIZE:
        if (app && wParam != SIZE_MINIMIZED) {
            app->renderer_.Resize(LOWORD(lParam), HIWORD(lParam));
        }
        return 0;
    case WM_CLOSE:
        if (!app || app->CanClose()) DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

void Application::ApplyDpiScale(const float scale) {
    const float nextScale = std::clamp(scale, 1.0f, 4.0f);
    if (std::abs(nextScale - dpiScale_) < 0.01f) return;
    dpiScale_ = nextScale;
    if (!imguiBackendsInitialized_ || !ImGui::GetCurrentContext()) return;

    ImGui_ImplDX11_InvalidateDeviceObjects();
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    if (!LoadUiFont(io, dpiScale_, uiLanguage_)) {
        SetStatus("A Windows UI font could not be loaded; localized text may not render.", true);
    }
    ImGui::StyleColorsDark();
    ImGui::GetStyle().WindowRounding = 4.0f;
    ImGui::GetStyle().ScaleAllSizes(dpiScale_);
    ImGui_ImplDX11_CreateDeviceObjects();
}

void Application::ReloadUiFont() {
    uiFontReloadPending_ = false;
    if (!imguiBackendsInitialized_ || !ImGui::GetCurrentContext()) return;
    ImGui_ImplDX11_InvalidateDeviceObjects();
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    if (!LoadUiFont(io, dpiScale_, uiLanguage_)) {
        SetStatus("A Windows UI font could not be loaded; localized text may not render.", true);
    }
    ImGui_ImplDX11_CreateDeviceObjects();
}

const char* Application::Tr(const std::string_view english) const noexcept {
    return Translate(uiLanguage_, english).data();
}

std::string Application::LocalizedMessage(const std::string_view message) const {
    const std::string_view exact = Translate(uiLanguage_, message);
    if (uiLanguage_ == UiLanguage::English || exact != message) return std::string(exact);

    constexpr std::array prefixes{
        std::string_view{"Codex ImageGen is ready via"},
        std::string_view{"Codex App Server is unavailable:"},
        std::string_view{"Codex CLI candidates were found, but none could start App Server"},
    };
    for (const std::string_view prefix : prefixes) {
        if (!message.starts_with(prefix)) continue;
        return std::string(Translate(uiLanguage_, prefix)) +
            std::string(message.substr(prefix.size()));
    }
    return std::string(message);
}

std::string Application::WindowLabel(const std::string_view english,
                                     const std::string_view stableId) const {
    return std::string(Translate(uiLanguage_, english)) + "###" + std::string(stableId);
}

bool Application::SelectUiLanguage(const UiLanguage language) {
    CodexRequestSettings settingsToSave = persistedSettings_;
    settingsToSave.language = std::string(UiLanguageCode(language));
    std::string error;
    if (!SaveCodexRequestSettings(settingsPath_, settingsToSave, error)) {
        settingsMessage_ = error;
        SetStatus(error, true);
        return false;
    }
    persistedSettings_ = std::move(settingsToSave);
    codexSettings_.language = persistedSettings_.language;
    settingsLoadedFromDisk_ = true;
    settingsMessage_.clear();
    if (uiLanguage_ != language) {
        uiLanguage_ = language;
        uiFontReloadPending_ = true;
    }
    return true;
}

void Application::DrawUi() {
    PollModelImport();
    const bool popupOpen = openImportPopup_ || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    const KeyboardShortcutContext shortcutContext{
        !popupOpen && !activeProjectionId_.has_value(), !popupOpen && textureLoaded_,
        !popupOpen && textureHistory_.CanUndo(), !popupOpen && textureHistory_.CanRedo()};
    for (const KeyboardCommand command : PollKeyboardShortcuts(shortcutContext)) {
        switch (command) {
        case KeyboardCommand::OpenObj: OpenObj(); break;
        case KeyboardCommand::OpenTexture: OpenTexture(); break;
        case KeyboardCommand::SaveTexture: SaveTexture(false); break;
        case KeyboardCommand::UndoTexture: UndoTexture(); break;
        case KeyboardCommand::RedoTexture: RedoTexture(); break;
        }
    }
    DrawMenuBar();
    const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
    const ImGuiID dockspace = ImGui::DockSpaceOverViewport(0, mainViewport);
    if (!dockLayoutInitialized_) {
        dockLayoutInitialized_ = true;
        ImGui::DockBuilderRemoveNode(dockspace);
        ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dockspace, mainViewport->WorkSize);
        ImGuiID right = 0;
        ImGuiID center = dockspace;
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.28f, &right, &center);
        ImGuiID bottom = 0;
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.30f, &bottom, &center);
        ImGui::DockBuilderDockWindow(WindowLabel("3D Viewport", "3DViewportWindow").c_str(), center);
        ImGui::DockBuilderDockWindow(WindowLabel("Projection Tools", "ProjectionToolsWindow").c_str(), right);
        ImGui::DockBuilderDockWindow(WindowLabel("Texture Preview", "TexturePreviewWindow").c_str(), bottom);
        ImGui::DockBuilderDockWindow(WindowLabel("Session Temp", "SessionTempWindow").c_str(), bottom);
        ImGui::DockBuilderFinish(dockspace);
    }
    DrawViewport();
    DrawTools();
    DrawTexturePreview();
    DrawSessionTemp();
}

void Application::DrawMenuBar() {
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::BeginMenu(Tr("File"))) {
        const bool primaryAssetLoadingEnabled = !activeProjectionId_.has_value();
        if (ImGui::MenuItem(Tr("Open Model..."), "Ctrl+O", false, primaryAssetLoadingEnabled)) OpenObj();
        if (ImGui::MenuItem(Tr("Open Texture PNG..."), "Ctrl+T", false,
                            primaryAssetLoadingEnabled)) OpenTexture();
        if (ImGui::MenuItem(Tr("Add Reference Model..."))) AddReferenceAsset();
        ImGui::Separator();
        if (ImGui::MenuItem(Tr("Save Texture"), "Ctrl+S", false, textureLoaded_)) SaveTexture(false);
        if (ImGui::MenuItem(Tr("Save Texture As..."), nullptr, false, textureLoaded_)) SaveTexture(true);
        ImGui::Separator();
        if (ImGui::MenuItem(Tr("Exit"))) PostMessageW(window_, WM_CLOSE, 0, 0);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(Tr("Edit"))) {
        if (ImGui::MenuItem(Tr("Undo Texture"), "Ctrl+Z", false, textureHistory_.CanUndo())) UndoTexture();
        if (ImGui::MenuItem(Tr("Redo Texture"), "Ctrl+Y", false, textureHistory_.CanRedo())) RedoTexture();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(Tr("Settings"))) {
        if (ImGui::BeginMenu(Tr("Language"))) {
            constexpr std::array languages{UiLanguage::English, UiLanguage::Japanese,
                                           UiLanguage::Korean};
            for (const UiLanguage language : languages) {
                if (ImGui::MenuItem(NativeLanguageName(language).data(), nullptr,
                                    uiLanguage_ == language)) {
                    SelectUiLanguage(language);
                }
            }
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

void Application::DrawViewport() {
    const std::string windowLabel = WindowLabel("3D Viewport", "3DViewportWindow");
    ImGui::Begin(windowLabel.c_str(), nullptr,
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const auto drawLasso = [this](const ImVec2 topLeft) {
        if (!lassoActive_ || lassoPoints_.size() < 2) return;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (std::size_t i = 1; i < lassoPoints_.size(); ++i) {
            draw->AddLine(ImVec2(topLeft.x + lassoPoints_[i - 1].x,
                                 topLeft.y + lassoPoints_[i - 1].y),
                          ImVec2(topLeft.x + lassoPoints_[i].x,
                                 topLeft.y + lassoPoints_[i].y),
                          IM_COL32(255, 205, 40, 255), 2.0f);
        }
    };
    std::optional<std::uint64_t> closeTab;
    if (ImGui::BeginTabBar("ViewportTabs", ImGuiTabBarFlags_Reorderable)) {
        const std::string mainTabLabel = WindowLabel("Main Viewport", "MainViewportTab");
        if (ImGui::BeginTabItem(mainTabLabel.c_str())) {
            ActivateMainViewport();
            Vec2 available{std::max(ImGui::GetContentRegionAvail().x, 1.0f),
                           std::max(ImGui::GetContentRegionAvail().y, 1.0f)};
            renderer_.SetOriginalTexturePreview(mainOriginalTexturePreview_);
            renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
            renderer_.SetMeshOverlays(meshLoaded_ && importedModel_ && showVertexColors_, showUvOverlaps_);
            renderer_.RenderViewport(static_cast<std::uint32_t>(available.x),
                                     static_cast<std::uint32_t>(available.y), camera_);
            renderer_.SetMeshOverlays(false, false);
            const ImVec2 topLeft = ImGui::GetCursorScreenPos();
            const ImVec2 afterCanvas{topLeft.x, topLeft.y + available.y};
            ImGui::Image(reinterpret_cast<ImTextureID>(renderer_.ViewportTexture()),
                         ImVec2(available.x, available.y));
            bool viewportHovered = ImGui::IsItemHovered();
            if (meshLoaded_) {
                const SquareCropFrame crop = CenteredSquare(available);
                const ImU32 color = IM_COL32(70, 210, 255, 255);
                const ImVec2 minimum{topLeft.x + crop.origin.x, topLeft.y + crop.origin.y};
                const ImVec2 maximum{minimum.x + crop.side, minimum.y + crop.side};
                ImDrawList* draw = ImGui::GetWindowDrawList();
                draw->AddRect(minimum, maximum, color, 0.0f, 0, 2.0f * dpiScale_);
                draw->AddText(ImVec2(minimum.x + 6.0f * dpiScale_, minimum.y + 5.0f * dpiScale_),
                              color, Tr("ImageGen 1:1 crop"));
            }

            const char* workingLabel = Tr("Working");
            const char* originalLabel = Tr("Original");
            const ImGuiStyle& style = ImGui::GetStyle();
            const float padding = 9.0f * dpiScale_;
            const float rowHeight = ImGui::GetFrameHeight();
            const float labelWidth = std::max(ImGui::CalcTextSize(workingLabel).x,
                                              ImGui::CalcTextSize(originalLabel).x);
            const ImVec2 panelSize{padding * 2.0f + rowHeight + style.ItemInnerSpacing.x +
                                       labelWidth,
                                   padding * 2.0f + rowHeight * 2.0f + style.ItemSpacing.y};
            const ImVec2 panelMin{topLeft.x + available.x - panelSize.x - 12.0f * dpiScale_,
                                  topLeft.y + 12.0f * dpiScale_};
            const ImVec2 panelMax{panelMin.x + panelSize.x, panelMin.y + panelSize.y};
            ImDrawList* overlay = ImGui::GetWindowDrawList();
            overlay->AddRectFilled(panelMin, panelMax, IM_COL32(18, 22, 28, 225),
                                   9.0f * dpiScale_);
            overlay->AddRect(panelMin, panelMax, IM_COL32(105, 125, 145, 210),
                             9.0f * dpiScale_, 0, 1.0f * dpiScale_);
            ImGui::SetCursorScreenPos({panelMin.x + padding, panelMin.y + padding});
            ImGui::BeginGroup();
            if (ImGui::RadioButton(workingLabel, !mainOriginalTexturePreview_))
                mainOriginalTexturePreview_ = false;
            if (ImGui::RadioButton(originalLabel, mainOriginalTexturePreview_))
                mainOriginalTexturePreview_ = true;
            ImGui::EndGroup();
            renderer_.SetOriginalTexturePreview(mainOriginalTexturePreview_);
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const bool panelHovered = mouse.x >= panelMin.x && mouse.y >= panelMin.y &&
                mouse.x <= panelMax.x && mouse.y <= panelMax.y;
            viewportHovered = viewportHovered && !panelHovered;
            ImGui::SetCursorScreenPos(afterCanvas);
            HandleViewportInput({topLeft.x, topLeft.y}, available, nullptr, viewportHovered);
            drawLasso(topLeft);
            ImGui::EndTabItem();
        }

        for (auto& tab : projectionTabs_) {
            std::string visible = std::string(Tr("Projection")) + " " + std::to_string(tab.id);
            if (tab.generationStartedAt && codex_.IsBusy(tab.id)) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - *tab.generationStartedAt).count();
                visible += " (" + FormatImageGenDuration(elapsed) + ")";
            }
            const std::string label = visible + "###ProjectionTab" + std::to_string(tab.id);
            bool open = true;
            const ImGuiTabItemFlags flags = pendingProjectionSelection_ == tab.id
                ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
            if (ImGui::BeginTabItem(label.c_str(), &open, flags)) {
                pendingProjectionSelection_.reset();
                ActivateProjectionTab(tab);
                Vec2 available{std::max(ImGui::GetContentRegionAvail().x, 1.0f),
                               std::max(ImGui::GetContentRegionAvail().y, 1.0f)};
                const char* workingLabel = Tr("Working");
                const char* generatedLabel = Tr("Generated Image");
                const char* originalLabel = Tr("Original");
                const ImGuiStyle& style = ImGui::GetStyle();
                const float padding = 9.0f * dpiScale_;
                const float rowHeight = ImGui::GetFrameHeight();
                const float badgeSide = rowHeight * 0.78f;
                const float labelWidth = std::max({ImGui::CalcTextSize(workingLabel).x,
                                                   ImGui::CalcTextSize(generatedLabel).x,
                                                   ImGui::CalcTextSize(originalLabel).x});
                const ImVec2 panelSize{padding * 2.0f + rowHeight + badgeSide +
                                           style.ItemInnerSpacing.x * 2.0f + labelWidth,
                                       padding * 2.0f + rowHeight * 3.0f +
                                           style.ItemSpacing.y * 2.0f};
                const float panelMargin = 12.0f * dpiScale_;
                const Vec2 drawSize = available;
                const ImVec2 regionTopLeft = ImGui::GetCursorScreenPos();
                const ImVec2 afterCanvas{regionTopLeft.x, regionTopLeft.y + available.y};
                const ImVec2 topLeft = regionTopLeft;
                ImGui::SetCursorScreenPos(topLeft);
                if (!tab.projectionLoaded && tab.viewMode == ProjectionViewMode::GeneratedFull) {
                    tab.viewMode = ProjectionViewMode::Working;
                }
                if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                    !ImGui::GetIO().WantTextInput) {
                    if (ImGui::IsKeyPressed(ImGuiKey_1)) {
                        tab.viewMode = ProjectionViewMode::Working;
                    } else if (ImGui::IsKeyPressed(ImGuiKey_2) && tab.projectionLoaded) {
                        tab.viewMode = ProjectionViewMode::GeneratedFull;
                    } else if (ImGui::IsKeyPressed(ImGuiKey_3)) {
                        tab.viewMode = ProjectionViewMode::Original;
                    }
                }
                const bool showOriginal = tab.viewMode == ProjectionViewMode::Original;
                ProjectionPreviewMode previewMode = ProjectionPreviewMode::Disabled;
                if (tab.projectionLoaded && !tab.projectionUploadPending &&
                    tab.viewMode == ProjectionViewMode::GeneratedFull) {
                    previewMode = ProjectionPreviewMode::Full;
                } else if (tab.projectionLoaded && !tab.projectionUploadPending &&
                           !tab.maskUploadPending && !tab.applied &&
                           tab.viewMode == ProjectionViewMode::Working) {
                    const bool hasUvPreview = workingPreviewProjectionId_ == tab.id &&
                        renderer_.HasWorkingProjectionPreview();
                    previewMode = hasUvPreview ? ProjectionPreviewMode::Disabled
                                               : ProjectionPreviewMode::Masked;
                }
                renderer_.SetOriginalTexturePreview(showOriginal);
                renderer_.SetProjectionPreviewMode(previewMode);
                const float maskWidth = static_cast<float>(std::max(tab.mask.Width(), 1u));
                const float maskHeight = static_cast<float>(std::max(tab.mask.Height(), 1u));
                renderer_.SetProjectionOffset(tab.projectionOffsetPixels.x / maskWidth,
                                              tab.projectionOffsetPixels.y / maskHeight);
                const Vec2 displayUvMin = tab.displayTransform.MinimumUv();
                const SquareCropFrame crop = CenteredSquare(drawSize);
                const float displaySpan = tab.displayTransform.Span();
                const Vec2 renderedUvMin{
                    displayUvMin.x - crop.origin.x / crop.side * displaySpan,
                    displayUvMin.y - crop.origin.y / crop.side * displaySpan};
                const Vec2 renderedUvMax{
                    displayUvMin.x + (drawSize.x - crop.origin.x) / crop.side * displaySpan,
                    displayUvMin.y + (drawSize.y - crop.origin.y) / crop.side * displaySpan};
                renderer_.RenderViewportRegion(static_cast<std::uint32_t>(drawSize.x),
                                               static_cast<std::uint32_t>(drawSize.y), tab.camera,
                                               renderedUvMin, renderedUvMax);
                ImGui::Image(reinterpret_cast<ImTextureID>(renderer_.ViewportTexture()),
                             ImVec2(drawSize.x, drawSize.y));
                bool viewportHovered = ImGui::IsItemHovered();

                const ImVec2 panelMin{regionTopLeft.x + available.x - panelSize.x - panelMargin,
                                      topLeft.y + 12.0f * dpiScale_};
                const ImVec2 panelMax{panelMin.x + panelSize.x, panelMin.y + panelSize.y};
                ImDrawList* overlay = ImGui::GetWindowDrawList();
                overlay->AddRectFilled(panelMin, panelMax, IM_COL32(18, 22, 28, 225),
                                       9.0f * dpiScale_);
                overlay->AddRect(panelMin, panelMax, IM_COL32(105, 125, 145, 210),
                                 9.0f * dpiScale_, 0, 1.0f * dpiScale_);
                ImGui::SetCursorScreenPos({panelMin.x + padding, panelMin.y + padding});
                ImGui::BeginGroup();
                if (ShortcutModeRadio("WorkingMode", "1", workingLabel,
                                      tab.viewMode == ProjectionViewMode::Working,
                                      true, dpiScale_)) {
                    tab.viewMode = ProjectionViewMode::Working;
                }
                if (ShortcutModeRadio("GeneratedMode", "2", generatedLabel,
                                      tab.viewMode == ProjectionViewMode::GeneratedFull,
                                      tab.projectionLoaded, dpiScale_)) {
                    tab.viewMode = ProjectionViewMode::GeneratedFull;
                }
                if (ShortcutModeRadio("OriginalMode", "3", originalLabel,
                                      tab.viewMode == ProjectionViewMode::Original,
                                      true, dpiScale_)) {
                    tab.viewMode = ProjectionViewMode::Original;
                }
                ImGui::EndGroup();
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                const bool panelHovered = mouse.x >= panelMin.x && mouse.y >= panelMin.y &&
                    mouse.x <= panelMax.x && mouse.y <= panelMax.y;
                if (panelHovered && lassoActive_ &&
                    ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    lassoActive_ = false;
                    lassoPoints_.clear();
                }
                viewportHovered = viewportHovered && !panelHovered;
                ImGui::SetCursorScreenPos(afterCanvas);
                HandleViewportInput({topLeft.x, topLeft.y}, drawSize, &tab, viewportHovered);
                drawLasso(topLeft);
                const ImU32 color = IM_COL32(255, 196, 48, 255);
                const ImVec2 minimum{topLeft.x + crop.origin.x, topLeft.y + crop.origin.y};
                const ImVec2 maximum{minimum.x + crop.side, minimum.y + crop.side};
                ImDrawList* draw = ImGui::GetWindowDrawList();
                draw->AddRect(minimum, maximum, color, 0.0f, 0, 2.0f * dpiScale_);
                std::array<char, 128> cropLabel{};
                std::snprintf(cropLabel.data(), cropLabel.size(), "%s  %.0f%%",
                              Tr("Locked projection crop"), tab.displayTransform.zoom * 100.0f);
                draw->AddText(ImVec2(minimum.x + 6.0f * dpiScale_, minimum.y + 5.0f * dpiScale_),
                              color, cropLabel.data());
                const Vec2 localMouse{mouse.x - topLeft.x, mouse.y - topLeft.y};
                const bool brushAvailable = tab.projectionLoaded && !tab.applied &&
                    !codex_.IsBusy(tab.id) && !useLasso_ &&
                    tab.viewMode == ProjectionViewMode::Working &&
                    tab.mask.Width() != 0 && tab.mask.Height() != 0;
                if (brushAvailable && viewportHovered && crop.Contains(localMouse)) {
                    const bool erasing = ImGui::IsMouseDown(ImGuiMouseButton_Right);
                    const ImU32 brushColor = erasing
                        ? IM_COL32(255, 85, 85, 235)
                        : IM_COL32(70, 220, 255, 235);
                    draw->PushClipRect(minimum, maximum, true);
                    const float displayBrushRadius = tab.brushRadius * tab.displayTransform.zoom;
                    draw->AddCircleFilled(mouse, displayBrushRadius,
                                          erasing ? IM_COL32(255, 70, 70, 35)
                                                  : IM_COL32(70, 220, 255, 35),
                                          48);
                    draw->AddCircle(mouse, displayBrushRadius, IM_COL32(0, 0, 0, 230),
                                    48, 4.0f * dpiScale_);
                    draw->AddCircle(mouse, displayBrushRadius, brushColor,
                                    48, 2.0f * dpiScale_);
                    const float cross = 4.0f * dpiScale_;
                    draw->AddLine({mouse.x - cross, mouse.y}, {mouse.x + cross, mouse.y},
                                  brushColor, 1.5f * dpiScale_);
                    draw->AddLine({mouse.x, mouse.y - cross}, {mouse.x, mouse.y + cross},
                                  brushColor, 1.5f * dpiScale_);
                    draw->PopClipRect();
                }
                ImGui::EndTabItem();
            }
            if (!open) closeTab = tab.id;
        }
        ImGui::EndTabBar();
    }
    if (closeTab) CloseProjectionTab(*closeTab);
    ImGui::End();
}

void Application::HandleViewportInput(const Vec2& topLeft, const Vec2& size, ProjectionTab* tab,
                                      const bool hovered) {
    const ImGuiIO& io = ImGui::GetIO();
    const Vec2 local{io.MousePos.x - topLeft.x, io.MousePos.y - topLeft.y};
    if (hovered && tab != nullptr) {
        const SquareCropFrame crop = CenteredSquare(size);
        const Vec2 anchor{
            (local.x - crop.origin.x) / crop.side,
            (local.y - crop.origin.y) / crop.side};
        if (io.MouseWheel != 0.0f) {
            tab->displayTransform.ZoomAt(
                tab->displayTransform.zoom * std::pow(1.15f, io.MouseWheel), anchor);
        }
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
            if (io.KeyShift && tab->projectionLoaded) {
                tab->projectionOffsetPixels.x += io.MouseDelta.x /
                    (crop.side * tab->displayTransform.zoom) * tab->mask.Width();
                tab->projectionOffsetPixels.y += io.MouseDelta.y /
                    (crop.side * tab->displayTransform.zoom) * tab->mask.Height();
                tab->projectionOffsetPixels.x = std::clamp(
                    tab->projectionOffsetPixels.x,
                    -static_cast<float>(tab->mask.Width()),
                    static_cast<float>(tab->mask.Width()));
                tab->projectionOffsetPixels.y = std::clamp(
                    tab->projectionOffsetPixels.y,
                    -static_cast<float>(tab->mask.Height()),
                    static_cast<float>(tab->mask.Height()));
                RefreshProjectionWorkingPreview(*tab);
            } else if (tab->displayTransform.zoom > ProjectionViewTransform::MinimumZoom) {
                tab->displayTransform.PanByViewDelta(
                    {io.MouseDelta.x / crop.side, io.MouseDelta.y / crop.side});
            }
        }
    }
    if (hovered && tab == nullptr && editMode_ == EditMode::Navigate) {
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Right)) {
            camera_.yaw += io.MouseDelta.x * 0.008f;
            camera_.pitch = std::clamp(camera_.pitch + io.MouseDelta.y * 0.008f, -1.5f, 1.5f);
        }
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
            const float scale = camera_.distance * 0.0015f;
            camera_.target.x += io.MouseDelta.x * scale;
            camera_.target.y += io.MouseDelta.y * scale;
        }
        if (io.MouseWheel != 0.0f) {
            camera_.distance = std::max(0.001f, camera_.distance * std::pow(0.88f, io.MouseWheel));
        }
    }

    if (!hovered || !meshLoaded_) return;
    if (tab == nullptr && ImGui::IsKeyPressed(ImGuiKey_F)) FitCamera();
    if (tab == nullptr && editMode_ == EditMode::Face) {
        if (!useLasso_ && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            const auto triangle = renderer_.PickTriangle(
                static_cast<std::uint32_t>(std::clamp(local.x, 0.0f, size.x - 1)),
                static_cast<std::uint32_t>(std::clamp(local.y, 0.0f, size.y - 1)));
            if (triangle < selectedFaces_.size()) {
                if (!io.KeyCtrl) std::fill(selectedFaces_.begin(), selectedFaces_.end(), 0);
                selectedFaces_[triangle] = selectedFaces_[triangle] ? 0 : 1;
                renderer_.SetSelectedFaces(selectedFaces_);
            }
        } else if (useLasso_) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                lassoActive_ = true;
                lassoPoints_.clear();
            }
            if (lassoActive_ && ImGui::IsMouseDown(ImGuiMouseButton_Left)) lassoPoints_.push_back(local);
            if (lassoActive_ && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                const auto triangles = renderer_.PickTrianglesInLasso(lassoPoints_);
                if (!io.KeyCtrl) std::fill(selectedFaces_.begin(), selectedFaces_.end(), 0);
                for (const auto triangle : triangles) {
                    if (triangle < selectedFaces_.size()) selectedFaces_[triangle] = 1;
                }
                renderer_.SetSelectedFaces(selectedFaces_);
                lassoActive_ = false;
            }
        }
    } else if (tab != nullptr && tab->viewMode == ProjectionViewMode::Working &&
               tab->projectionLoaded && !tab->applied &&
               !codex_.IsBusy(tab->id) && tab->mask.Width() != 0 && tab->mask.Height() != 0) {
        const SquareCropFrame crop = CenteredSquare(size);
        const bool insideCrop = crop.Contains(local);
        const Vec2 viewUv{(local.x - crop.origin.x) / crop.side,
                          (local.y - crop.origin.y) / crop.side};
        const Vec2 sourceUv = tab->displayTransform.ViewToSource(viewUv);
        const float maskScale = static_cast<float>(tab->mask.Width()) /
            crop.side;
        if (!useLasso_) {
            const bool painting = ImGui::IsMouseDown(ImGuiMouseButton_Left) ||
                                  ImGui::IsMouseDown(ImGuiMouseButton_Right);
            if (painting && insideCrop) {
                const bool include = ImGui::IsMouseDown(ImGuiMouseButton_Left);
                if (tab->mask.PaintCircle(sourceUv.x * tab->mask.Width(),
                                          sourceUv.y * tab->mask.Height(),
                                          tab->brushRadius * maskScale, include)) {
                    ApplyMaskChange(*tab);
                }
            }
        } else {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && insideCrop) {
                lassoActive_ = true;
                lassoPoints_.clear();
            }
            if (lassoActive_ && ImGui::IsMouseDown(ImGuiMouseButton_Left)) lassoPoints_.push_back(local);
            if (lassoActive_ && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                std::vector<Vec2> maskPoints;
                maskPoints.reserve(lassoPoints_.size());
                for (const Vec2 point : lassoPoints_) {
                    const Vec2 pointViewUv{
                        (point.x - crop.origin.x) / crop.side,
                        (point.y - crop.origin.y) / crop.side};
                    const Vec2 pointSourceUv = tab->displayTransform.ViewToSource(pointViewUv);
                    maskPoints.push_back({pointSourceUv.x * tab->mask.Width(),
                                          pointSourceUv.y * tab->mask.Height()});
                }
                if (tab->mask.ApplyLasso(maskPoints, maskInclude_)) ApplyMaskChange(*tab);
                lassoActive_ = false;
            }
        }
    }
}

void Application::DrawTools() {
    const std::string windowLabel = WindowLabel("Projection Tools", "ProjectionToolsWindow");
    ImGui::Begin(windowLabel.c_str());
    ProjectionTab* tab = ActiveProjectionTab();
    if (tab == nullptr) {
        const auto& style = ImGui::GetStyle();
        const float half = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * 0.5f;
        const bool wide = half > std::max(ImGui::CalcTextSize(Tr("Open Model")).x,
            ImGui::CalcTextSize(Tr("Open Texture PNG")).x) + 2 * style.FramePadding.x;
        ImGui::BeginDisabled(modelImportFuture_.valid() || pendingModel_.has_value());
        if (ImGui::Button(Tr("Open Model"), {wide ? half : -1.0f,0})) OpenObj();
        if (wide) ImGui::SameLine();
        if (ImGui::Button(Tr("Open Texture PNG"), {-1,0})) OpenTexture();
        if (RecentPrimaryAssetsAvailable() && ImGui::Button(Tr("Load last files"), {-1,0}))
            OpenRecentPrimaryAssets();
        ImGui::EndDisabled();
        if (meshLoaded_) {
            ImGui::TextWrapped(Tr("Model: %s"), Narrow(mesh_.SourcePath().filename()).c_str());
            ImGui::Text(Tr("Triangles: %zu"), mesh_.TriangleCount());
        }
        if (textureLoaded_) {
            ImGui::TextWrapped(Tr("Texture: %s (%ux%u)"), texturePath_.empty() ? Tr("Imported Base Color") : Narrow(texturePath_.filename()).c_str(),
                        sourceTexture_.Width(), sourceTexture_.Height());
        }
    } else {
        ImGui::SeparatorText(Tr("Locked projection source"));
        ImGui::BeginChild("LockedSourceInfo", ImVec2(0, 164.0f * dpiScale_), true);
        ImGui::TextColored(ImVec4(0.45f, 0.85f, 1, 1),
                           Tr("Read-only snapshot for Projection %llu"),
                           static_cast<unsigned long long>(tab->id));
        ImGui::Text(Tr("Model: %s"), Narrow(tab->sourceModelPath.filename()).c_str());
        ImGui::Text(Tr("Triangles: %zu"), mesh_.TriangleCount());
        ImGui::Text(Tr("Texture: %s (%ux%u)"), tab->sourceTexturePath.empty() ? Tr("Imported Base Color") : Narrow(tab->sourceTexturePath.filename()).c_str(),
                    sourceTexture_.Width(), sourceTexture_.Height());
        ImGui::Text(Tr("Offline capture: %u x %u"), tab->frame.width, tab->frame.height);
        ImGui::Text("Codex: %s / %s", tab->model.c_str(), tab->reasoningEffort.c_str());
        const auto hiddenCount = std::count(tab->hiddenFaces.begin(), tab->hiddenFaces.end(),
                                            std::uint8_t{1});
        ImGui::Text(Tr("Frozen hidden faces: %zu"), hiddenCount);
        ImGui::TextDisabled(Tr("Model and Base Color loading is available only in Main Viewport."));
        ImGui::EndChild();
    }
    DrawModelImport();
    tab = ActiveProjectionTab();
    if (meshLoaded_ && !mesh_.UvOverlapCheckComplete())
        ImGui::TextWrapped("%s", Tr("UV overlap analysis is incomplete for this model."));
    if (meshLoaded_ && mesh_.UvOverlapCount() > 0) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1, 0.65f, 0.2f, 1), Tr("Warning: %zu overlapping UV pair(s)"),
                           mesh_.UvOverlapCount());
        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
        HelpIcon("UvOverlapWarning",
                 Tr("Shared or mirrored UVs may let the opposite local-X side overwrite the bake."));
        if (!tab) ImGui::Checkbox(Tr("Highlight overlapping faces"), &showUvOverlaps_);
    }

    SectionHeaderWithHelp(
        "ImageGenReferenceSets", Tr("ImageGen reference sets"),
        Tr("Reference sets are viewport/ImageGen context only. Toggle them off manually while projection painting if desired."));
    if (ImGui::Button(Tr("Add reference model"))) AddReferenceAsset();
    ImGui::SameLine();
    ImGui::BeginDisabled(referenceAssets_.empty());
    bool& showReferences = tab == nullptr ? referenceAssetsVisible_ : tab->referenceAssetsVisible;
    if (ImGui::Checkbox(tab == nullptr ? Tr("Show in viewport") : Tr("Show in this projection tab"),
                        &showReferences)) {
        renderer_.SetReferenceAssetsVisible(showReferences);
    }
    ImGui::EndDisabled();
    std::optional<std::size_t> removeReference;
    for (std::size_t i = 0; i < referenceAssets_.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        ImGui::Text("%s + %s", Narrow(referenceAssets_[i].objPath.filename()).c_str(),
                    Narrow(referenceAssets_[i].texturePath.filename()).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(Tr("Remove"))) removeReference = i;
        ImGui::PopID();
    }
    if (removeReference) RemoveReferenceAsset(*removeReference);
    if (!referenceAssets_.empty()) {
        if (ImGui::Button(Tr("Clear all references"))) {
            referenceAssets_.clear();
            renderer_.ClearReferenceAssets();
            SetStatus("All inference reference sets were removed.");
        }
    }
    renderer_.SetReferenceAssetsVisible(
        tab == nullptr ? referenceAssetsVisible_ : tab->referenceAssetsVisible);

    SectionHeaderWithHelp(
        "ViewportDisplay", Tr("Viewport display"),
        Tr("Shading is off by default; Base Color is shown unchanged."));
    if (ImGui::Checkbox(Tr("Neutral shading"), &shadingEnabled_)) {
        renderer_.SetShadingEnabled(shadingEnabled_);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!meshLoaded_ || activeProjectionId_.has_value());
    if (ImGui::Button(Tr("Fit primary view (F)"))) FitCamera();
    ImGui::EndDisabled();
    if (ImGui::ColorEdit3(Tr("Background color"), viewportBackgroundColor_.data(),
                          ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_DisplayRGB |
                              ImGuiColorEditFlags_PickerHueWheel)) {
        renderer_.SetViewportBackgroundColor(viewportBackgroundColor_);
    }
    if (tab == nullptr) {
        ImGui::SeparatorText(Tr("Main viewport mode"));
        if (ImGui::RadioButton(Tr("Navigate"), editMode_ == EditMode::Navigate)) editMode_ = EditMode::Navigate;
        ImGui::SameLine();
        if (ImGui::RadioButton(Tr("Faces"), editMode_ == EditMode::Face)) editMode_ = EditMode::Face;
        if (editMode_ == EditMode::Face) ImGui::Checkbox(Tr("Lasso"), &useLasso_);
    }

    if (tab == nullptr && editMode_ == EditMode::Face) {
        const auto selectedCount = std::count(selectedFaces_.begin(), selectedFaces_.end(), std::uint8_t{1});
        ImGui::Text(Tr("Selected faces: %zu"), selectedCount);
        if (ImGui::Button(Tr("Hide selected")) && selectedCount > 0) HideSelectedFaces();
        ImGui::SameLine();
        if (ImGui::Button(Tr("Undo hide")) && !hiddenHistory_.empty()) UndoHiddenFaces();
        ImGui::SameLine();
        if (ImGui::Button(Tr("Show all"))) ShowAllFaces();
    }

    if (tab == nullptr) {
        ImGui::SeparatorText(Tr("Create projection tab"));
        ImGui::TextWrapped(Tr("Generate captures the cyan square immediately, then opens an independent locked painting tab. The main viewport remains usable."));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(Tr("ImageGen prompt"));
        ImGui::SameLine();
        DrawPromptHistory();
        ImGui::InputTextMultiline("##ImageGenPrompt", generationPrompt_.data(),
                                  generationPrompt_.size(), ImVec2(-1, 90.0f * dpiScale_));
        const auto& models = codex_.Models();
        const CodexModelInfo* selectedModel = FindModel(models, codexSettings_.model);
        const std::string modelDisplayName = selectedModel
            ? selectedModel->displayName : codexSettings_.model;
        const std::string modelSummary = modelDisplayName + " (" +
            codexSettings_.reasoningEffort + ")";
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(modelSummary.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(Tr("Model settings"))) {
            ImGui::OpenPopup("CodexModelSettingsPopup");
        }
        if (ImGui::BeginPopup("CodexModelSettingsPopup")) {
            ImGui::SetNextItemWidth(300.0f * dpiScale_);
            if (ImGui::BeginCombo(Tr("Codex model"), modelDisplayName.c_str())) {
                for (const auto& model : models) {
                    const bool selected = model.id == codexSettings_.model;
                    if (ImGui::Selectable(model.displayName.c_str(), selected)) {
                        codexSettings_.model = model.id;
                        if (!SupportsEffort(model, codexSettings_.reasoningEffort)) {
                            codexSettings_.reasoningEffort = SupportsEffort(model, "medium")
                                ? "medium" : model.defaultReasoningEffort;
                        }
                        settingsChanged_ = true;
                        settingsMessage_.clear();
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            selectedModel = FindModel(models, codexSettings_.model);
            if (selectedModel) {
                ImGui::SetNextItemWidth(300.0f * dpiScale_);
            }
            if (selectedModel && ImGui::BeginCombo(Tr("Reasoning effort"),
                                                   codexSettings_.reasoningEffort.c_str())) {
                for (const auto& option : selectedModel->supportedReasoningEfforts) {
                    const bool selected = option.value == codexSettings_.reasoningEffort;
                    if (ImGui::Selectable(option.value.c_str(), selected)) {
                        codexSettings_.reasoningEffort = option.value;
                        settingsChanged_ = true;
                        settingsMessage_.clear();
                    }
                    if (ImGui::IsItemHovered() && !option.description.empty()) {
                        ImGui::SetTooltip("%s", option.description.c_str());
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::EndPopup();
        }
        if (settingsChanged_ || !settingsLoadedFromDisk_) {
            ImGui::TextDisabled(Tr("Pending: saved beside the executable immediately before generation."));
        } else {
            ImGui::TextDisabled(Tr("Loaded from CodexTex.settings.json."));
        }
        if (!settingsMessage_.empty()) {
            ImGui::TextColored(ImVec4(1, 0.35f, 0.3f, 1), "%s", settingsMessage_.c_str());
        }
        const bool cleanupPending = codex_.IsClearingTemporaryFiles();
        const bool canGenerate = !cleanupPending && meshLoaded_ && textureLoaded_ && codex_.IsAvailable() &&
                                 generationPrompt_[0] != '\0';
        ImGui::BeginDisabled(!canGenerate);
        if (ImGui::Button(Tr("Generate from current view"))) CreateProjectionTab(true);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(cleanupPending || !meshLoaded_ || !textureLoaded_);
        if (ImGui::Button(Tr("External PNG from current view"))) CreateProjectionTab(false);
        ImGui::EndDisabled();
        if (cleanupPending) {
            ImGui::TextDisabled(Tr("Wait for temporary file cleanup before creating a projection."));
        }
    } else {
        ImGui::SeparatorText(Tr("Projection workspace"));
        ImGui::TextColored(ImVec4(0.45f, 0.85f, 1, 1),
                           Tr("Camera and visibility are locked for this tab"));
        if (codex_.IsBusy(tab->id)) {
            const double elapsedSeconds = tab->generationStartedAt
                ? std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - *tab->generationStartedAt).count()
                : 0.0;
            const float progress = EstimateImageGenProgress(
                elapsedSeconds, codexSettings_.lastImageGenDurationSeconds);
            const ImGuiStyle& style = ImGui::GetStyle();
            const float cancelWidth = ImGui::CalcTextSize(Tr("Cancel AI")).x +
                style.FramePadding.x * 2.0f;
            const float progressWidth = std::max(
                1.0f, ImGui::GetContentRegionAvail().x -
                cancelWidth - style.ItemSpacing.x);
            const std::string progressLabel = std::string(Tr("Generating")) + " " +
                FormatImageGenDuration(static_cast<std::int64_t>(elapsedSeconds));
            ImGui::ProgressBar(progress, ImVec2(progressWidth, 0.0f), "");
            const ImVec2 progressMin = ImGui::GetItemRectMin();
            const ImVec2 progressMax = ImGui::GetItemRectMax();
            const ImVec2 textSize = ImGui::CalcTextSize(progressLabel.c_str());
            const ImVec2 textPosition{
                progressMin.x + (progressMax.x - progressMin.x - textSize.x) * 0.5f,
                progressMin.y + (progressMax.y - progressMin.y - textSize.y) * 0.5f};
            ImDrawList* progressDraw = ImGui::GetWindowDrawList();
            progressDraw->PushClipRect(progressMin, progressMax, true);
            progressDraw->AddText({textPosition.x + 1.0f, textPosition.y + 1.0f},
                                  IM_COL32(0, 0, 0, 190), progressLabel.c_str());
            progressDraw->AddText(textPosition, ImGui::GetColorU32(ImGuiCol_Text),
                                  progressLabel.c_str());
            progressDraw->PopClipRect();
            ImGui::SameLine();
            if (ImGui::Button(Tr("Cancel AI"))) codex_.Cancel(tab->id);
        } else {
            ImGui::BeginDisabled(tab->applied);
            if (ImGui::Button(Tr("Open/replace external PNG"))) OpenProjection(*tab);
            ImGui::EndDisabled();
        }
        if (tab->projectionLoaded) {
            std::string projectionLabel = Narrow(tab->projectionPath.filename());
            if (tab->generationDurationSeconds) {
                projectionLabel += " (" +
                    FormatImageGenDuration(*tab->generationDurationSeconds) + ")";
            }
            ImGui::Text(Tr("Projection: %s"), projectionLabel.c_str());
        }

        SectionHeaderWithHelp(
            "MaskAndBakeHelp", Tr("Mask and bake"),
            Tr("Wheel zooms the locked view. Middle-drag pans it; Shift+middle-drag shifts the generated image."));
        ImGui::BeginDisabled(!tab->projectionLoaded || codex_.IsBusy(tab->id) || tab->applied);
        ImGui::Checkbox(Tr("Lasso"), &useLasso_);
        if (!useLasso_) ImGui::SliderFloat(Tr("Brush radius"), &tab->brushRadius, 2.0f, 160.0f, "%.0f px");
        if (useLasso_) ImGui::Checkbox(Tr("Lasso includes area"), &maskInclude_);
        if (ImGui::SliderInt(Tr("Inward feather"), &tab->featherRadius, 0, 128, "%d px")) {
            ApplyMaskChange(*tab);
        }
        float projectionOffset[]{tab->projectionOffsetPixels.x, tab->projectionOffsetPixels.y};
        const float shiftLimit = static_cast<float>(std::max(tab->mask.Width(), 1u));
        if (ImGui::DragFloat2(Tr("Projection shift"), projectionOffset, 1.0f,
                              -shiftLimit, shiftLimit, "%.0f px")) {
            tab->projectionOffsetPixels = {projectionOffset[0], projectionOffset[1]};
            renderer_.SetProjectionOffset(tab->projectionOffsetPixels.x / shiftLimit,
                                          tab->projectionOffsetPixels.y / shiftLimit);
            RefreshProjectionWorkingPreview(*tab);
        }
        ImGui::SameLine();
        if (ImGui::Button(Tr("Reset shift"))) {
            tab->projectionOffsetPixels = {};
            renderer_.SetProjectionOffset(0.0f, 0.0f);
            RefreshProjectionWorkingPreview(*tab);
        }
        if (ImGui::Button(Tr("Clear mask"))) {
            if (tab->mask.Clear(false)) ApplyMaskChange(*tab);
        }
        ImGui::SameLine();
        if (ImGui::Button(Tr("Select all visible"))) {
            if (tab->mask.Clear(true)) ApplyMaskChange(*tab);
        }
        if (ImGui::SliderFloat(Tr("Max surface angle"), &tab->maxAngleDegrees,
                               0.0f, 89.0f, "%.0f deg")) {
            RefreshProjectionWorkingPreview(*tab);
        }
        const char* sideFilterLabels[]{Tr("Paint both local-X sides"), Tr("Ignore local -X side"),
                                       Tr("Ignore local +X side")};
        int sideFilter = static_cast<int>(tab->localSideFilter);
        if (ImGui::Combo(Tr("Mirrored UV side"), &sideFilter, sideFilterLabels,
                         static_cast<int>(std::size(sideFilterLabels)))) {
            tab->localSideFilter = static_cast<LocalSideFilter>(sideFilter);
            renderer_.SetLocalSideFilter(tab->localSideFilter);
            RefreshProjectionWorkingPreview(*tab);
        }
        ImGui::EndDisabled();
        if (tab->baseTextureRevision != textureRevision_) {
            ImGui::TextColored(ImVec4(1, 0.75f, 0.25f, 1),
                               Tr("Shared texture changed since this tab was created; bake uses the latest texture."));
        }
        ImGui::BeginDisabled(!tab->projectionLoaded || codex_.IsBusy(tab->id) || tab->applied);
        if (ImGui::Button(tab->applied ? Tr("Already baked") : Tr("Bake into shared texture"))) Bake(*tab);
        ImGui::EndDisabled();
        ImGui::SameLine();
        const bool closeRequested = ImGui::Button(Tr("Close tab"));
        const ImVec4 tabStatusColor = tab->statusIsError
            ? ImVec4(1, 0.35f, 0.3f, 1) : ImVec4(0.7f, 0.85f, 0.75f, 1);
        const std::string localizedStatus = LocalizedMessage(tab->status);
        ImGui::TextColored(tabStatusColor, "%s", localizedStatus.c_str());
        if (closeRequested) CloseProjectionTab(tab->id);
    }

    const std::string localizedAvailability = LocalizedMessage(codex_.AvailabilityMessage());
    ImGui::TextWrapped("%s", localizedAvailability.c_str());
    if (!imageGenLogPath_.empty()) {
        ImGui::TextWrapped(Tr("ImageGen log: %s"), Narrow(imageGenLogPath_).c_str());
    }
    if (!codex_.IsAvailable() && !codex_.IsStarting() && !codex_.IsBusy() &&
        !codex_.IsClearingTemporaryFiles()) {
        if (ImGui::Button(Tr("Retry Codex detection"))) {
            const bool started = codex_.Start(sessionDirectory_);
            NormalizeCodexSettings();
            SetStatus(codex_.AvailabilityMessage(), !started);
        }
    }

    ImGui::BeginDisabled(!textureHistory_.CanUndo());
    if (ImGui::Button(Tr("Undo"))) UndoTexture();
    ImGui::EndDisabled();

    ImGui::Separator();
    const ImVec4 statusColor = statusIsError_ ? ImVec4(1, 0.35f, 0.3f, 1) : ImVec4(0.7f, 0.85f, 0.75f, 1);
    const std::string localizedStatus = LocalizedMessage(status_);
    ImGui::TextColored(statusColor, "%s", localizedStatus.c_str());
    ImGui::End();
}

void Application::DrawPromptHistory() {
    const bool hasHistory = !codexSettings_.imageGenPromptHistory.empty();
    ImGui::BeginDisabled(!hasHistory);
    if (ImGui::Button(Tr("History"))) {
        selectedPromptHistoryIndex_.reset();
        ImGui::OpenPopup("PromptHistoryPopup");
    }
    ImGui::EndDisabled();

    ImGui::SetNextWindowSizeConstraints(ImVec2(360.0f * dpiScale_, 0.0f),
                                        ImVec2(640.0f * dpiScale_, 420.0f * dpiScale_));
    if (!ImGui::BeginPopup("PromptHistoryPopup")) return;

    ImGui::TextUnformatted(Tr("Prompt history"));
    ImGui::Separator();
    const auto nowUnixSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::optional<std::size_t> deleteIndex;
    for (std::size_t index = 0; index < codexSettings_.imageGenPromptHistory.size(); ++index) {
        ImGui::PushID(static_cast<int>(index));
        const bool selected = selectedPromptHistoryIndex_ == index;
        const float deleteWidth = selected
            ? ImGui::CalcTextSize(Tr("Delete")).x + ImGui::GetStyle().FramePadding.x * 2.0f +
                  ImGui::GetStyle().ItemSpacing.x
            : 0.0f;
        const ImageGenPromptHistoryEntry& entry = codexSettings_.imageGenPromptHistory[index];
        const std::string label = FormatPromptHistoryAge(entry.lastUsedUnixSeconds,
                                                          nowUnixSeconds) + "  " +
            PromptExcerpt(entry.prompt);
        if (ImGui::Selectable(label.c_str(), selected,
                              ImGuiSelectableFlags_DontClosePopups,
                              ImVec2(std::max(1.0f, ImGui::GetContentRegionAvail().x - deleteWidth),
                                     0.0f))) {
            generationPrompt_.fill('\0');
            const std::string& prompt = entry.prompt;
            const std::size_t length = std::min(prompt.size(), generationPrompt_.size() - 1);
            std::memcpy(generationPrompt_.data(), prompt.data(), length);
            selectedPromptHistoryIndex_ = index;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36.0f);
            ImGui::TextUnformatted(entry.prompt.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        if (selected) {
            ImGui::SameLine();
            if (ImGui::SmallButton(Tr("Delete"))) deleteIndex = index;
        }
        ImGui::PopID();
    }
    if (deleteIndex && DeletePromptHistoryEntry(*deleteIndex)) {
        selectedPromptHistoryIndex_.reset();
    }
    ImGui::EndPopup();
}

void Application::DrawTexturePreview() {
    const std::string windowLabel = WindowLabel("Texture Preview", "TexturePreviewWindow");
    ImGui::Begin(windowLabel.c_str());
    if (textureLoaded_ && renderer_.WorkingTexture()) {
        const ImVec2 available = ImGui::GetContentRegionAvail();
        const float aspect = static_cast<float>(sourceTexture_.Width()) / sourceTexture_.Height();
        ImVec2 size{available.x, available.x / aspect};
        if (size.y > available.y) size = {available.y * aspect, available.y};
        ImGui::Image(reinterpret_cast<ImTextureID>(renderer_.WorkingTexture()), size);
    } else {
        ImGui::TextUnformatted(Tr("No PNG texture loaded."));
    }
    ImGui::End();
}

void Application::DrawSessionTemp() {
    const std::string windowLabel = WindowLabel("Session Temp", "SessionTempWindow");
    ImGui::Begin(windowLabel.c_str());
    if (tempFilesDirty_) RefreshTempFiles();
    ImGui::TextWrapped(Tr("Session folder: %s"), Narrow(sessionDirectory_).c_str());
    if (ImGui::Button(Tr("Refresh"))) RefreshTempFiles();
    ImGui::SameLine();
    ImGui::BeginDisabled(selectedTempFile_.empty());
    if (ImGui::Button(Tr("Delete selected"))) DeleteTempFile(selectedTempFile_);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(tempFiles_.empty() || codex_.IsClearingTemporaryFiles());
    if (ImGui::Button(Tr("Delete all temp files"))) DeleteAllTempFiles();
    ImGui::EndDisabled();

    const float listWidth = std::max(ImGui::GetContentRegionAvail().x * 0.42f,
                                     220.0f * dpiScale_);
    ImGui::BeginChild("TempFileList", ImVec2(listWidth, 0), true);
    if (tempFiles_.empty()) ImGui::TextDisabled(Tr("No session temporary files."));
    for (const auto& file : tempFiles_) {
        const auto relative = file.path.lexically_relative(sessionDirectory_);
        const std::string label = Narrow(relative) + "  (" + FileSizeLabel(file.size) + ")";
        if (ImGui::Selectable(label.c_str(), selectedTempFile_ == file.path)) {
            SelectTempFile(file.path);
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginGroup();
    if (selectedTempFile_.empty()) {
        ImGui::TextDisabled(Tr("Select a file to inspect its contents."));
    } else {
        ImGui::TextWrapped("%s", Narrow(selectedTempFile_.filename()).c_str());
        if (!tempPreviewMessage_.empty()) {
            ImGui::TextWrapped("%s", Tr(tempPreviewMessage_));
        }
        if (!tempPreviewImage_.Empty() && renderer_.SessionPreviewTexture()) {
            const ImVec2 available = ImGui::GetContentRegionAvail();
            const float aspect = static_cast<float>(tempPreviewImage_.Width()) /
                tempPreviewImage_.Height();
            ImVec2 size{available.x, available.x / aspect};
            if (size.y > available.y) size = {available.y * aspect, available.y};
            ImGui::Image(reinterpret_cast<ImTextureID>(renderer_.SessionPreviewTexture()), size);
        } else if (!tempPreviewText_.empty()) {
            ImGui::BeginChild("TempTextContents", ImVec2(0, 0), true,
                              ImGuiWindowFlags_HorizontalScrollbar);
            ImGui::TextUnformatted(tempPreviewText_.data(),
                                   tempPreviewText_.data() + tempPreviewText_.size());
            ImGui::EndChild();
        }
    }
    ImGui::EndGroup();
    ImGui::End();
}

void Application::RefreshTempFiles() {
    tempFiles_.clear();
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator iterator(
             sessionDirectory_, std::filesystem::directory_options::skip_permission_denied,
             error), end;
         !error && iterator != end; iterator.increment(error)) {
        if (!iterator->is_regular_file(error)) {
            error.clear();
            continue;
        }
        const auto size = iterator->file_size(error);
        if (error) {
            error.clear();
            continue;
        }
        tempFiles_.push_back({iterator->path(), size});
    }
    std::ranges::sort(tempFiles_, {}, [](const TempFileInfo& file) {
        return file.path.generic_wstring();
    });
    if (!selectedTempFile_.empty() &&
        std::ranges::none_of(tempFiles_, [this](const TempFileInfo& file) {
            return file.path == selectedTempFile_;
        })) {
        selectedTempFile_.clear();
        tempPreviewImage_ = {};
        tempPreviewText_.clear();
        tempPreviewMessage_.clear();
        renderer_.ClearSessionPreviewImage();
    }
    tempFilesDirty_ = false;
}

void Application::SelectTempFile(const std::filesystem::path& path) {
    if (!IsInsideDirectory(sessionDirectory_, path)) {
        SetStatus("Refused to inspect a path outside the managed session folder.", true);
        return;
    }
    selectedTempFile_ = path;
    tempPreviewImage_ = {};
    tempPreviewText_.clear();
    tempPreviewMessage_.clear();
    renderer_.ClearSessionPreviewImage();

    std::wstring extension = path.extension().wstring();
    std::ranges::transform(extension, extension.begin(),
                           [](const wchar_t value) { return std::towlower(value); });
    if (extension == L".png") {
        std::string error;
        if (!tempPreviewImage_.LoadPng(path, error) ||
            !renderer_.SetSessionPreviewImage(tempPreviewImage_, error)) {
            tempPreviewImage_ = {};
            tempPreviewMessage_ = error;
            return;
        }
        tempPreviewMessage_ = std::to_string(tempPreviewImage_.Width()) + " x " +
            std::to_string(tempPreviewImage_.Height()) + " RGBA PNG";
        return;
    }

    constexpr std::size_t previewLimit = 64 * 1024;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        tempPreviewMessage_ = "Could not read this file.";
        return;
    }
    tempPreviewText_.resize(previewLimit);
    stream.read(tempPreviewText_.data(), static_cast<std::streamsize>(tempPreviewText_.size()));
    const auto bytesRead = static_cast<std::size_t>(stream.gcount());
    tempPreviewText_.resize(bytesRead);
    for (char& value : tempPreviewText_) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20 && value != '\r' && value != '\n' && value != '\t') value = '.';
    }
    std::error_code sizeError;
    const auto fileSize = std::filesystem::file_size(path, sizeError);
    tempPreviewMessage_ = !sizeError && fileSize > previewLimit
        ? "Showing the first 64 KiB." : "Text/binary preview.";
}

void Application::DeleteTempFile(const std::filesystem::path& path) {
    if (!IsInsideDirectory(sessionDirectory_, path)) {
        SetStatus("Refused to delete a path outside the managed session folder.", true);
        return;
    }
    std::vector<std::uint64_t> affectedTabs;
    for (const auto& tab : projectionTabs_) {
        if (tab.capturePath == path || tab.projectionPath == path) affectedTabs.push_back(tab.id);
    }
    std::wstring prompt = Wide(Tr("Delete this temporary file?")) + L"\n\n" +
        path.filename().wstring();
    if (!affectedTabs.empty()) {
        prompt += L"\n\n" + Wide(Tr("It is used by a projection workspace. That tab will be closed and its AI task cancelled."));
    }
    const std::wstring title = Wide(Tr("Delete temporary file"));
    if (MessageBoxW(window_, prompt.c_str(), title.c_str(),
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    for (const auto id : affectedTabs) CloseProjectionTab(id);
    if (!codex_.DeleteTemporaryFile(path)) {
        SetStatus("Could not queue temporary file deletion.", true);
        return;
    }
    selectedTempFile_.clear();
    tempPreviewImage_ = {};
    tempPreviewText_.clear();
    tempPreviewMessage_.clear();
    renderer_.ClearSessionPreviewImage();
    tempFilesDirty_ = true;
    SetStatus("Temporary file deletion queued.");
}

void Application::DeleteAllTempFiles() {
    std::error_code error;
    const auto tempRoot = std::filesystem::temp_directory_path(error);
    if (error || !IsInsideDirectory(tempRoot, sessionDirectory_) ||
        !sessionDirectory_.filename().wstring().starts_with(L"CodexTex-")) {
        SetStatus("The managed session folder failed its safety check.", true);
        return;
    }
    std::wstring prompt = Wide(Tr("Delete every file in this session temp folder?"));
    if (!projectionTabs_.empty()) {
        prompt += L"\n\n" + Wide(Tr("All projection workspace tabs will be closed and active AI tasks cancelled."));
    }
    const std::wstring title = Wide(Tr("Delete all session temporary files"));
    if (MessageBoxW(window_, prompt.c_str(), title.c_str(),
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    ClearProjectionTabs();
    selectedTempFile_.clear();
    tempPreviewImage_ = {};
    tempPreviewText_.clear();
    tempPreviewMessage_.clear();
    renderer_.ClearSessionPreviewImage();

    tempFilesDirty_ = true;
    if (!codex_.ClearTemporaryFiles()) {
        SetStatus("Could not queue temporary file deletion.", true);
        return;
    }
    SetStatus("Temporary file deletion queued.");
}

bool Application::OpenObj() {
    if (modelImportFuture_.valid() || pendingModel_) return false;
    const auto path = OpenFileDialog("Open model", L"3D models (*.obj;*.fbx;*.glb)\0*.obj;*.fbx;*.glb\0\0");
    if (path.empty()) return false;
    auto extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (extension != L".obj") return BeginModelImport(path);
    Mesh mesh;
    std::string error;
    if (!mesh.LoadObj(path, error)) {
        SetStatus(error, true);
        return false;
    }
    if (!renderer_.SetMesh(mesh, error)) { SetStatus(error, true); return false; }
    ClearProjectionTabs();
    importedModel_.reset();
    showVertexColors_ = showUvOverlaps_ = false;
    mesh_ = std::move(mesh);
    meshLoaded_ = true;
    renderer_.SetLocalSideFilter(LocalSideFilter::Both);
    hiddenFaces_.assign(mesh_.TriangleCount(), 0);
    selectedFaces_.assign(mesh_.TriangleCount(), 0);
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetSelectedFaces(selectedFaces_);
    hiddenHistory_.clear();
    camera_.yaw = 0.0f;
    camera_.pitch = 0.15f;
    camera_.fovDegrees = 45.0f;
    FitCamera();
    SetStatus(error.empty() ? "OBJ loaded." : error);
    RememberRecentPrimaryAssets();
    return true;
}

bool Application::OpenTexture() {
    const auto path = OpenFileDialog("Open Base Color PNG", L"PNG image (*.png)\0*.png\0\0");
    if (path.empty()) return false;
    if (importedModel_)
        return ActivateModelSurface(selectedModelSurface_, nullptr, path, editingGroup_.size() > 1);
    if (textureHistory_.IsDirty() && !CanClose()) return false;
    TextureImage image;
    std::string error;
    if (!image.LoadPng(path, error) ||
        !renderer_.SetSourceAndWorkingTexture(image, error)) {
        SetStatus(error, true);
        return false;
    }
    ClearProjectionTabs();
    sourceTexture_ = std::move(image);
    mainOriginalTexturePreview_ = false;
    texturePath_ = path;
    confirmTexturePath_ = false;
    textureLoaded_ = true;
    textureHistory_.Clear();
    ++textureRevision_;
    SetStatus("Texture PNG loaded.");
    RememberRecentPrimaryAssets();
    return true;
}

bool Application::RecentPrimaryAssetsAvailable() const {
    if (!HasRecentPrimaryAssetPair(codexSettings_)) return false;
    std::error_code objError;
    std::error_code textureError;
    return std::filesystem::is_regular_file(codexSettings_.recentObjPath, objError) &&
           !objError &&
           ((codexSettings_.recentSurfaceIndex >= 0 && codexSettings_.recentTexturePath.empty()) ||
            (std::filesystem::is_regular_file(codexSettings_.recentTexturePath, textureError) && !textureError));
}

void Application::RememberRecentPrimaryAssets() {
    if (!meshLoaded_ || !textureLoaded_) return;

    CodexRequestSettings settingsToSave = persistedSettings_;
    settingsToSave.language = codexSettings_.language;
    settingsToSave.recentObjPath = mesh_.SourcePath();
    settingsToSave.recentTexturePath = texturePath_;
    settingsToSave.recentSurfaceIndex = importedModel_ ? static_cast<std::int64_t>(selectedModelSurface_) : -1;
    settingsToSave.recentSurfaceName = importedModel_ ? importedModel_->surfaces[selectedModelSurface_].name : "";
    settingsToSave.recentGroup.clear();
    if (importedModel_ && editingGroup_.size() > 1)
        for (auto i : editingGroup_) settingsToSave.recentGroup.push_back(importedModel_->surfaces[i].name);
    std::string error;
    if (!SaveCodexRequestSettings(settingsPath_, settingsToSave, error)) {
        settingsMessage_ = error;
        SetStatus("The assets loaded, but their paths could not be saved.", true);
        return;
    }

    persistedSettings_ = settingsToSave;
    codexSettings_.recentObjPath = settingsToSave.recentObjPath;
    codexSettings_.recentTexturePath = settingsToSave.recentTexturePath;
    codexSettings_.recentSurfaceIndex = settingsToSave.recentSurfaceIndex;
    codexSettings_.recentSurfaceName = settingsToSave.recentSurfaceName;
    codexSettings_.recentGroup = settingsToSave.recentGroup;
    settingsLoadedFromDisk_ = true;
    settingsMessage_.clear();
}

bool Application::OpenRecentPrimaryAssets() {
    if (modelImportFuture_.valid() || pendingModel_) return false;
    if (!RecentPrimaryAssetsAvailable()) {
        SetStatus("The last model or texture file is no longer available.", true);
        return false;
    }
    if (codexSettings_.recentSurfaceIndex >= 0)
        return BeginModelImport(codexSettings_.recentObjPath, false, true);
    if (textureHistory_.IsDirty() && !CanClose()) return false;

    const std::filesystem::path objPath = codexSettings_.recentObjPath;
    const std::filesystem::path texturePath = codexSettings_.recentTexturePath;
    Mesh mesh;
    TextureImage texture;
    std::string error;
    if (!mesh.LoadObj(objPath, error)) {
        SetStatus(error, true);
        return false;
    }
    if (!texture.LoadPng(texturePath, error)) {
        SetStatus(error, true);
        return false;
    }

    ImportedModel recentModel;
    ModelSurface recentSurface;
    recentSurface.mesh = mesh;
    recentSurface.baseColor = texture;
    recentSurface.appearance.wrapU = recentSurface.appearance.wrapV = TextureWrap::Clamp;
    recentModel.surfaces.push_back(std::move(recentSurface));
    if (!renderer_.SetImportedModel(recentModel, 0, texture, error)) {
        SetStatus(error, true);
        return false;
    }
    ClearProjectionTabs();
    importedModel_.reset();
    mesh_ = std::move(mesh);
    sourceTexture_ = std::move(texture);
    texturePath_ = texturePath;
    confirmTexturePath_ = showVertexColors_ = showUvOverlaps_ = false;
    meshLoaded_ = true;
    textureLoaded_ = true;
    mainOriginalTexturePreview_ = false;
    renderer_.SetLocalSideFilter(LocalSideFilter::Both);
    hiddenFaces_.assign(mesh_.TriangleCount(), 0);
    selectedFaces_.assign(mesh_.TriangleCount(), 0);
    hiddenHistory_.clear();
    textureHistory_.Clear();
    camera_.yaw = 0.0f;
    camera_.pitch = 0.15f;
    camera_.fovDegrees = 45.0f;
    ++textureRevision_;
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetSelectedFaces(selectedFaces_);
    FitCamera();
    SetStatus("Last model and texture loaded.");
    return true;
}

bool Application::OpenProjection(ProjectionTab& tab) {
    const auto path = OpenFileDialog("Open projection PNG", L"PNG image (*.png)\0*.png\0\0");
    if (path.empty()) return false;
    TextureImage image;
    std::string error;
    if (!image.LoadPng(path, error)) {
        SetStatus(error, true);
        return false;
    }
    if (image.Width() != image.Height()) {
        SetStatus("Projection PNG must be square to match the ImageGen crop.", true);
        return false;
    }
    if (activeProjectionId_ == tab.id && !renderer_.SetProjectionImage(image, error)) {
        tab.status = error;
        tab.statusIsError = true;
        return false;
    }
    tab.projectionImage = std::move(image);
    tab.projectionUploadPending = activeProjectionId_ != tab.id;
    tab.projectionPath = path;
    tab.projectionLoaded = true;
    tab.status = "External projection PNG loaded.";
    tab.statusIsError = false;
    if (activeProjectionId_ == tab.id) {
        RefreshProjectionWorkingPreview(tab);
    }
    CleanupProjectionTemp(tab);
    return true;
}

bool Application::AddReferenceAsset() {
    if (modelImportFuture_.valid() || pendingModel_) return false;
    const auto objPath = OpenFileDialog("Open reference model",
                                        L"3D models (*.obj;*.fbx;*.glb)\0*.obj;*.fbx;*.glb\0\0");
    if (objPath.empty()) return false;
    auto extension = objPath.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (extension != L".obj") return BeginModelImport(objPath, true);
    const auto texturePath = OpenFileDialog("Open texture for the reference OBJ",
                                            L"PNG image (*.png)\0*.png\0\0");
    if (texturePath.empty()) return false;

    Mesh mesh;
    TextureImage texture;
    std::string error;
    if (!mesh.LoadObj(objPath, error)) {
        SetStatus("Reference OBJ: " + error, true);
        return false;
    }
    if (!texture.LoadPng(texturePath, error)) {
        SetStatus("Reference texture: " + error, true);
        return false;
    }
    if (!renderer_.AddReferenceAsset(mesh, texture, error)) {
        SetStatus(error, true);
        return false;
    }
    referenceAssets_.push_back({std::move(mesh), std::move(texture), objPath, texturePath, {}});
    renderer_.SetReferenceAssetsVisible(referenceAssetsVisible_);
    SetStatus("Inference reference OBJ + PNG added. It will never be baked or saved.");
    return true;
}

void Application::RemoveReferenceAsset(const std::size_t index) {
    if (index >= referenceAssets_.size()) return;
    referenceAssets_.erase(referenceAssets_.begin() + static_cast<std::ptrdiff_t>(index));
    if (RebuildReferenceAssets()) SetStatus("Inference reference set removed.");
}

bool Application::RebuildReferenceAssets() {
    renderer_.ClearReferenceAssets();
    std::string error;
    for (const auto& asset : referenceAssets_) {
        if (!(asset.model ? renderer_.AddReferenceModel(*asset.model, error) :
              renderer_.AddReferenceAsset(asset.mesh, asset.texture, error))) {
            SetStatus("Could not rebuild reference viewport assets: " + error, true);
            return false;
        }
    }
    renderer_.SetReferenceAssetsVisible(referenceAssetsVisible_);
    return true;
}

bool Application::SaveTexture(const bool choosePath) {
    if (!textureLoaded_) return false;
    std::filesystem::path path = texturePath_;
    if (choosePath || path.empty() || confirmTexturePath_) {
        if (confirmTexturePath_ && !path.empty())
            path = mesh_.SourcePath().parent_path() / (path.stem().wstring() + L"_edited.png");
        path = SaveFileDialog("Save Base Color PNG", L"PNG image (*.png)\0*.png\0\0", path);
        if (path.empty()) return false;
    }
    auto extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (extension != L".png") {
        SetStatus("Choose a .png filename for the edited texture.", true);
        return false;
    }
    TextureImage current;
    std::string error;
    if (!renderer_.ReadWorkingTexture(current, error) || !current.SavePng(path, error)) {
        SetStatus(error, true);
        return false;
    }
    texturePath_ = path;
    confirmTexturePath_ = false;
    textureHistory_.MarkSaved();
    if (importedModel_) {
        UpdateGroupImage(*importedModel_, editingGroup_, current, path);
    }
    RememberRecentPrimaryAssets();
    SetStatus("Texture PNG saved. The source model is unchanged.");
    return true;
}

bool Application::CreateProjectionTab(const bool generate) {
    if (codex_.IsClearingTemporaryFiles()) {
        SetStatus("Wait for temporary file cleanup before creating a projection.");
        return false;
    }
    if (!meshLoaded_ || !textureLoaded_) return false;
    std::fill(selectedFaces_.begin(), selectedFaces_.end(), 0);
    renderer_.SetSelectedFaces(selectedFaces_);
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetReferenceAssetsVisible(referenceAssetsVisible_);
    renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
    ProjectionTab tab;
    tab.id = nextProjectionId_++;
    tab.camera = CameraForSquareCrop(camera_, renderer_.ViewportWidth(),
                                     renderer_.ViewportHeight());
    tab.hiddenFaces = hiddenFaces_;
    tab.referenceAssetsVisible = referenceAssetsVisible_;
    tab.captureShadingEnabled = shadingEnabled_;
    tab.captureBackgroundColor = viewportBackgroundColor_;
    tab.prompt = generationPrompt_.data();
    tab.sourceModelPath = mesh_.SourcePath();
    tab.sourceTexturePath = texturePath_;
    if (importedModel_) {
        tab.sourceMaterialName = importedModel_->surfaces[selectedModelSurface_].name;
        tab.sourceTextureKey = importedModel_->surfaces[selectedModelSurface_].textureKey;
    }
    tab.referencePaths.reserve(referenceAssets_.size());
    for (const auto& reference : referenceAssets_) {
        tab.referencePaths.emplace_back(reference.objPath, reference.texturePath);
    }
    tab.baseTextureRevision = textureRevision_;
    tab.model = codexSettings_.model;
    tab.reasoningEffort = codexSettings_.reasoningEffort;
    tab.temporaryDirectory = sessionDirectory_ /
        (L"projection-" + std::to_wstring(tab.id));
    std::error_code directoryError;
    std::filesystem::create_directories(tab.temporaryDirectory, directoryError);
    if (directoryError) {
        SetStatus("Could not create a temporary projection directory.", true);
        return false;
    }
    tab.capturePath = tab.temporaryDirectory / L"capture.png";
    TextureImage capture;
    std::string error;
    if (!renderer_.CaptureFrame(tab.camera, kOfflineCaptureSize, kOfflineCaptureSize,
                                capture, tab.frame, error) ||
        !capture.SavePng(tab.capturePath, error)) {
        SetStatus(error, true);
        CleanupProjectionTemp(tab);
        ActivateMainViewport();
        return false;
    }
    tempFilesDirty_ = true;
    tab.mask.Resize(capture.Width(), capture.Height(), false);
    ProjectionTab& created = projectionTabs_.Add(std::move(tab));
    pendingProjectionSelection_ = created.id;
    ActivateProjectionTab(created);
    if (generate) {
        AddImageGenPromptToHistory(codexSettings_, generationPrompt_.data());
        selectedPromptHistoryIndex_.reset();
        created.generationStartedAt = std::chrono::steady_clock::now();
        created.status = "ImageGen request is starting.";
        if (!SaveCodexSettingsForRequest() ||
            !codex_.BeginGeneration(created.id, created.capturePath,
                                    generationPrompt_.data(), created.model,
                                    created.reasoningEffort)) {
            created.generationStartedAt.reset();
            created.status = "Could not start ImageGen; an external PNG can still be loaded.";
            created.statusIsError = true;
            CleanupProjectionTemp(created);
        }
    } else if (!OpenProjection(created)) {
        CloseProjectionTab(created.id);
        return false;
    }
    SetStatus("Projection workspace created; the main viewport remains available.");
    return true;
}

bool Application::DeletePromptHistoryEntry(const std::size_t index) {
    if (index >= codexSettings_.imageGenPromptHistory.size()) return false;
    CodexRequestSettings settingsToSave = persistedSettings_;
    settingsToSave.imageGenPromptHistory = codexSettings_.imageGenPromptHistory;
    settingsToSave.imageGenPromptHistory.erase(
        settingsToSave.imageGenPromptHistory.begin() + static_cast<std::ptrdiff_t>(index));
    std::string error;
    if (!SaveCodexRequestSettings(settingsPath_, settingsToSave, error)) {
        settingsMessage_ = error;
        SetStatus("Could not save prompt history.", true);
        return false;
    }
    persistedSettings_ = settingsToSave;
    codexSettings_.imageGenPromptHistory = settingsToSave.imageGenPromptHistory;
    settingsLoadedFromDisk_ = true;
    settingsMessage_.clear();
    return true;
}

bool Application::SaveCodexSettingsForRequest() {
    std::string error;
    if (!SaveCodexRequestSettings(settingsPath_, codexSettings_, error)) {
        settingsMessage_ = error;
        SetStatus(error, true);
        return false;
    }
    persistedSettings_ = codexSettings_;
    settingsLoadedFromDisk_ = true;
    settingsChanged_ = false;
    settingsMessage_.clear();
    return true;
}

void Application::RecordGenerationDuration(ProjectionTab& tab) {
    if (!tab.generationStartedAt || tab.generationDurationRecorded) return;
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - *tab.generationStartedAt).count();
    codexSettings_.lastImageGenDurationSeconds = std::clamp<std::int64_t>(
        std::max<std::int64_t>(duration, 1), 1, 24 * 60 * 60);
    tab.generationDurationSeconds = codexSettings_.lastImageGenDurationSeconds;
    tab.generationDurationRecorded = true;

    CodexRequestSettings settingsToSave = persistedSettings_;
    settingsToSave.lastImageGenDurationSeconds = codexSettings_.lastImageGenDurationSeconds;
    std::string error;
    if (!SaveCodexRequestSettings(settingsPath_, settingsToSave, error)) {
        settingsMessage_ = error;
        return;
    }
    persistedSettings_ = std::move(settingsToSave);
    settingsLoadedFromDisk_ = true;
    settingsMessage_.clear();
}

void Application::NormalizeCodexSettings() {
    const auto& models = codex_.Models();
    if (models.empty()) return;
    const CodexModelInfo* model = FindModel(models, codexSettings_.model);
    if (!model) {
        const CodexModelInfo* defaultModel = FindModel(models, "gpt-5.6-sol");
        model = defaultModel ? defaultModel : &models.front();
        codexSettings_.model = model->id;
        settingsChanged_ = settingsLoadedFromDisk_;
    }
    if (!SupportsEffort(*model, codexSettings_.reasoningEffort)) {
        codexSettings_.reasoningEffort = SupportsEffort(*model, "medium")
            ? "medium" : model->defaultReasoningEffort;
        settingsChanged_ = settingsLoadedFromDisk_;
    }
}

Application::ProjectionTab* Application::FindProjectionTab(const std::uint64_t id) {
    return projectionTabs_.Find(id);
}

Application::ProjectionTab* Application::ActiveProjectionTab() {
    return activeProjectionId_ ? FindProjectionTab(*activeProjectionId_) : nullptr;
}

void Application::ActivateMainViewport() {
    renderer_.SetOriginalTexturePreview(mainOriginalTexturePreview_);
    renderer_.SetProjectionOffset(0.0f, 0.0f);
    if (!activeProjectionId_ && !rendererProjectionId_) return;
    activeProjectionId_.reset();
    rendererProjectionId_.reset();
    renderer_.ClearFrozenFrame();
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetSelectedFaces(selectedFaces_);
    renderer_.SetReferenceAssetsVisible(referenceAssetsVisible_);
    renderer_.SetLocalSideFilter(LocalSideFilter::Both);
    renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
    lassoActive_ = false;
    lassoPoints_.clear();
}

void Application::ActivateProjectionTab(ProjectionTab& tab) {
    activeProjectionId_ = tab.id;
    renderer_.SetOriginalTexturePreview(tab.viewMode == ProjectionViewMode::Original);
    const float maskWidth = static_cast<float>(std::max(tab.mask.Width(), 1u));
    const float maskHeight = static_cast<float>(std::max(tab.mask.Height(), 1u));
    renderer_.SetProjectionOffset(tab.projectionOffsetPixels.x / maskWidth,
                                  tab.projectionOffsetPixels.y / maskHeight);
    if (rendererProjectionId_ == tab.id) {
        if (tab.projectionLoaded && (tab.projectionUploadPending || tab.maskUploadPending)) {
            if (UploadProjectionMask(tab) && UploadProjectionImage(tab) && !tab.applied) {
                RefreshProjectionWorkingPreview(tab);
            }
        }
        return;
    }
    rendererProjectionId_ = tab.id;
    renderer_.ActivateProjectionFrame(tab.frame);
    renderer_.SetHiddenFaces(tab.hiddenFaces);
    std::vector<std::uint8_t> none(selectedFaces_.size(), 0);
    renderer_.SetSelectedFaces(none);
    renderer_.SetReferenceAssetsVisible(tab.referenceAssetsVisible);
    renderer_.SetLocalSideFilter(tab.localSideFilter);
    tab.maskUploadPending = true;
    tab.projectionUploadPending = true;
    const bool maskReady = UploadProjectionMask(tab);
    if (tab.projectionLoaded && UploadProjectionImage(tab)) {
        if (maskReady && !tab.applied && RefreshProjectionWorkingPreview(tab)) {
            renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
        } else {
            renderer_.SetProjectionPreviewMode(maskReady && !tab.applied
                ? ProjectionPreviewMode::Masked : ProjectionPreviewMode::Disabled);
        }
    } else {
        renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
    }
    lassoActive_ = false;
    lassoPoints_.clear();
}

void Application::CloseProjectionTab(const std::uint64_t id) {
    if (!projectionTabs_.Find(id)) return;
    projectionTabs_.Erase(id, [this](ProjectionTab& tab) {
        codex_.Forget(tab.id, !tab.temporaryCleanupBlocked);
    });
    const bool wasActive = activeProjectionId_ == id;
    if (workingPreviewProjectionId_ == id) {
        renderer_.ClearWorkingProjectionPreview();
        workingPreviewProjectionId_.reset();
    }
    tempFilesDirty_ = true;
    if (wasActive) {
        activeProjectionId_.reset();
        rendererProjectionId_.reset();
        renderer_.ClearFrozenFrame();
        renderer_.SetHiddenFaces(hiddenFaces_);
        renderer_.SetSelectedFaces(selectedFaces_);
        renderer_.SetReferenceAssetsVisible(referenceAssetsVisible_);
        renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
    }
}

void Application::ClearProjectionTabs() {
    projectionTabs_.EraseAll([this](ProjectionTab& tab) {
        codex_.Forget(tab.id, !tab.temporaryCleanupBlocked);
    });
    tempFilesDirty_ = true;
    renderer_.ClearWorkingProjectionPreview();
    workingPreviewProjectionId_.reset();
    activeProjectionId_.reset();
    pendingProjectionSelection_.reset();
    rendererProjectionId_.reset();
    renderer_.ClearFrozenFrame();
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetSelectedFaces(selectedFaces_);
    renderer_.SetReferenceAssetsVisible(referenceAssetsVisible_);
    renderer_.SetLocalSideFilter(LocalSideFilter::Both);
    renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
}

void Application::FitCamera() {
    const Vec3& low = mesh_.BoundsMin();
    const Vec3& high = mesh_.BoundsMax();
    camera_.target = {(low.x + high.x) * 0.5f, (low.y + high.y) * 0.5f, (low.z + high.z) * 0.5f};
    const float cp = std::cos(camera_.pitch);
    const Vec3 eyeDirection = Normalize({std::sin(camera_.yaw) * cp,
                                         std::sin(camera_.pitch),
                                         std::cos(camera_.yaw) * cp});
    const Vec3 forward{-eyeDirection.x, -eyeDirection.y, -eyeDirection.z};
    const Vec3 right = Normalize(Cross({0, 1, 0}, forward));
    const Vec3 up = Normalize(Cross(forward, right));
    const float aspect = renderer_.ViewportHeight() > 0
        ? static_cast<float>(renderer_.ViewportWidth()) / renderer_.ViewportHeight()
        : 16.0f / 9.0f;
    const float tanVertical = std::tan(camera_.fovDegrees * std::numbers::pi_v<float> / 360.0f);
    const float tanHorizontal = tanVertical * std::max(aspect, 0.1f);
    float requiredDistance = 0.0f;
    for (int corner = 0; corner < 8; ++corner) {
        const Vec3 point{(corner & 1) ? high.x : low.x,
                         (corner & 2) ? high.y : low.y,
                         (corner & 4) ? high.z : low.z};
        const Vec3 delta{point.x - camera_.target.x,
                         point.y - camera_.target.y,
                         point.z - camera_.target.z};
        const float towardEye = Dot(delta, eyeDirection);
        requiredDistance = std::max(requiredDistance,
            towardEye + std::abs(Dot(delta, right)) / std::max(tanHorizontal, 0.01f));
        requiredDistance = std::max(requiredDistance,
            towardEye + std::abs(Dot(delta, up)) / std::max(tanVertical, 0.01f));
    }
    const float dx = high.x - low.x;
    const float dy = high.y - low.y;
    const float dz = high.z - low.z;
    const float diagonal = std::sqrt(dx * dx + dy * dy + dz * dz);
    camera_.distance = std::max(requiredDistance * 1.12f, std::max(diagonal * 0.01f, 0.01f));
}

void Application::HideSelectedFaces() {
    hiddenHistory_.push_back(hiddenFaces_);
    for (std::size_t i = 0; i < hiddenFaces_.size(); ++i) {
        if (selectedFaces_[i]) hiddenFaces_[i] = 1;
    }
    std::fill(selectedFaces_.begin(), selectedFaces_.end(), 0);
    renderer_.SetHiddenFaces(hiddenFaces_);
    renderer_.SetSelectedFaces(selectedFaces_);
}

void Application::UndoHiddenFaces() {
    if (hiddenHistory_.empty()) return;
    hiddenFaces_ = std::move(hiddenHistory_.back());
    hiddenHistory_.pop_back();
    renderer_.SetHiddenFaces(hiddenFaces_);
}

void Application::ShowAllFaces() {
    hiddenHistory_.push_back(hiddenFaces_);
    std::fill(hiddenFaces_.begin(), hiddenFaces_.end(), 0);
    renderer_.SetHiddenFaces(hiddenFaces_);
}

void Application::ApplyMaskChange(ProjectionTab& tab) {
    tab.maskUploadPending = true;
    if (activeProjectionId_ != tab.id) return;
    RefreshProjectionWorkingPreview(tab);
}

bool Application::UploadProjectionMask(ProjectionTab& tab) {
    if (!tab.maskUploadPending) return true;
    if (!renderer_.SetMask(tab.mask, tab.featherRadius)) {
        tab.status = "Could not upload the projection mask.";
        tab.statusIsError = true;
        renderer_.ClearWorkingProjectionPreview();
        workingPreviewProjectionId_.reset();
        renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
        return false;
    }
    tab.maskUploadPending = false;
    return true;
}

bool Application::UploadProjectionImage(ProjectionTab& tab) {
    if (!tab.projectionLoaded) return false;
    if (!tab.projectionUploadPending) return true;
    std::string error;
    if (!renderer_.SetProjectionImage(tab.projectionImage, error)) {
        tab.status = error;
        tab.statusIsError = true;
        renderer_.ClearWorkingProjectionPreview();
        workingPreviewProjectionId_.reset();
        renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
        return false;
    }
    tab.projectionUploadPending = false;
    return true;
}

bool Application::RefreshProjectionWorkingPreview(ProjectionTab& tab) {
    if (rendererProjectionId_ != tab.id || !tab.projectionLoaded || tab.applied) return false;
    if (!UploadProjectionMask(tab) || !UploadProjectionImage(tab)) return false;
    const float maskWidth = static_cast<float>(std::max(tab.mask.Width(), 1u));
    const float maskHeight = static_cast<float>(std::max(tab.mask.Height(), 1u));
    renderer_.SetProjectionOffset(tab.projectionOffsetPixels.x / maskWidth,
                                  tab.projectionOffsetPixels.y / maskHeight);
    renderer_.SetLocalSideFilter(tab.localSideFilter);
    std::string error;
    if (!renderer_.RefreshWorkingProjectionPreview(tab.maxAngleDegrees, error)) {
        if (workingPreviewProjectionId_ == tab.id) {
            renderer_.ClearWorkingProjectionPreview();
            workingPreviewProjectionId_.reset();
        }
        tab.status = error;
        tab.statusIsError = true;
        return false;
    }
    workingPreviewProjectionId_ = tab.id;
    renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
    return true;
}

void Application::Bake(ProjectionTab& tab) {
    ActivateProjectionTab(tab);
    if (!UploadProjectionMask(tab) || !UploadProjectionImage(tab)) {
        SetStatus(tab.status, true);
        return;
    }
    TextureImage before;
    std::string error;
    if (!renderer_.ReadWorkingTexture(before, error)) {
        SetStatus(error, true);
        return;
    }
    if (!textureHistory_.ApplyChange(std::move(before), [&](std::string& bakeError) {
            return renderer_.BakeProjection(tab.maxAngleDegrees, bakeError);
        }, error)) {
        SetStatus(error, true);
        return;
    }
    ++textureRevision_;
    tab.applied = true;
    workingPreviewProjectionId_.reset();
    tab.status = "Projection baked into the shared working texture.";
    tab.statusIsError = false;
    renderer_.SetProjectionPreviewMode(ProjectionPreviewMode::Disabled);
    SetStatus("Projection baked into the working texture.");
}

void Application::UndoTexture() {
    if (!textureHistory_.CanUndo()) return;
    TextureImage current;
    std::string error;
    if (!renderer_.ReadWorkingTexture(current, error) ||
        !textureHistory_.Undo(std::move(current), [&](const TextureImage& image, std::string& uploadError) {
            return renderer_.SetWorkingTexture(image, uploadError);
        }, error)) {
        SetStatus(error, true);
        return;
    }
    workingPreviewProjectionId_.reset();
    ++textureRevision_;
    SetStatus("Texture change undone.");
    if (ProjectionTab* tab = ActiveProjectionTab()) RefreshProjectionWorkingPreview(*tab);
}

void Application::RedoTexture() {
    if (!textureHistory_.CanRedo()) return;
    TextureImage current;
    std::string error;
    if (!renderer_.ReadWorkingTexture(current, error) ||
        !textureHistory_.Redo(std::move(current), [&](const TextureImage& image, std::string& uploadError) {
            return renderer_.SetWorkingTexture(image, uploadError);
        }, error)) {
        SetStatus(error, true);
        return;
    }
    workingPreviewProjectionId_.reset();
    ++textureRevision_;
    SetStatus("Texture change redone.");
    if (ProjectionTab* tab = ActiveProjectionTab()) RefreshProjectionWorkingPreview(*tab);
}

void Application::CleanupProjectionTemp(ProjectionTab& tab) {
    if (tab.temporaryCleanupBlocked || tab.temporaryDirectory.empty()) return;
    if (!IsInsideDirectory(sessionDirectory_, tab.temporaryDirectory)) {
        SetStatus("Refused to clean a projection path outside the managed session folder.", true);
        return;
    }
    std::error_code error;
    std::filesystem::remove_all(tab.temporaryDirectory, error);
    if (error) {
        SetStatus("Could not clean the completed projection temporary files.", true);
        return;
    }
    tab.capturePath.clear();
    tab.temporaryDirectory.clear();
    tempFilesDirty_ = true;
}

void Application::HandleCodexEvents() {
    for (CodexEvent& event : codex_.PollEvents()) {
        ProjectionTab* tab = FindProjectionTab(event.jobId);
        if (!tab) {
            if (event.jobId == 0) {
                if (event.type == CodexEventType::TemporaryFilesCleared) {
                    projectionTabs_.ForgetRecoveryFiles();
                }
                tempFilesDirty_ = true;
                SetStatus(event.message, event.type == CodexEventType::Error);
                if (codex_.IsAvailable()) NormalizeCodexSettings();
            }
            continue;
        }
        if (event.type == CodexEventType::GeneratedImage) {
            tempFilesDirty_ = true;
            TextureImage image;
            std::string error;
            if (!image.LoadPng(event.imagePath, error) || image.Width() != image.Height()) {
                tab->status = error.empty()
                    ? "ImageGen result must be square to match the captured crop." : error;
                tab->statusIsError = true;
                continue;
            }
            RecordGenerationDuration(*tab);

            GenerationArchiveMetadata metadata;
            metadata.jobId = tab->id;
            metadata.prompt = tab->prompt;
            metadata.model = tab->model;
            metadata.reasoningEffort = tab->reasoningEffort;
            metadata.objPath = tab->sourceModelPath;
            metadata.texturePath = tab->sourceTexturePath;
            metadata.materialName = tab->sourceMaterialName;
            metadata.textureKey = tab->sourceTextureKey;
            metadata.cameraTarget = tab->camera.target;
            metadata.cameraYaw = tab->camera.yaw;
            metadata.cameraPitch = tab->camera.pitch;
            metadata.cameraDistance = tab->camera.distance;
            metadata.cameraFovDegrees = tab->camera.fovDegrees;
            metadata.captureWidth = tab->frame.width;
            metadata.captureHeight = tab->frame.height;
            metadata.cropX = tab->frame.cropX;
            metadata.cropY = tab->frame.cropY;
            metadata.cropSize = tab->frame.cropSize;
            for (std::size_t triangle = 0; triangle < tab->hiddenFaces.size(); ++triangle) {
                if (tab->hiddenFaces[triangle] != 0) {
                    metadata.hiddenTriangles.push_back(static_cast<std::uint32_t>(triangle));
                }
            }
            metadata.referenceAssetsVisible = tab->referenceAssetsVisible;
            metadata.shadingEnabled = tab->captureShadingEnabled;
            metadata.backgroundColor = tab->captureBackgroundColor;
            for (const auto& [objPath, texturePath] : tab->referencePaths) {
                metadata.references.push_back({objPath, texturePath});
            }
            GenerationArchivePaths archive;
            if (!SaveGenerationArchive(generationArchiveDirectory_, event.imagePath,
                                       metadata, archive, error)) {
                tab->temporaryCleanupBlocked = true;
                tab->status = "Could not archive the generated image; temporary files were kept. " +
                              error;
                tab->statusIsError = true;
                continue;
            }
            tab->projectionPath = archive.image;
            tab->metadataPath = archive.metadata;
            // The image is safely archived even if its display upload fails.
            codex_.FinishAfterGeneratedImage(tab->id, true);
            tab->capturePath.clear();
            tab->temporaryDirectory.clear();
            tab->projectionImage = std::move(image);
            tab->projectionUploadPending = true;
            tab->projectionLoaded = true;
            tab->status = "ImageGen result archived; refine the mask before baking.";
            tab->statusIsError = false;
            if (activeProjectionId_ == tab->id) {
                RefreshProjectionWorkingPreview(*tab);
            }
        } else {
            tab->status = event.message;
            tab->statusIsError = event.type == CodexEventType::Error;
        }
    }
    for (auto& tab : projectionTabs_) {
        if (!codex_.IsBusy(tab.id) && tab.generationStartedAt) {
            tab.generationStartedAt.reset();
            if (!tab.projectionLoaded && !tab.temporaryCleanupBlocked) {
                CleanupProjectionTemp(tab);
            }
        }
    }
}

void Application::SetStatus(std::string status, const bool error) {
    status_ = std::move(status);
    statusIsError_ = error;
}

std::filesystem::path Application::OpenFileDialog(const std::string_view title,
                                                  const wchar_t* filter) {
    std::array<wchar_t, 32768> path{};
    const std::wstring localizedTitle = Wide(Translate(uiLanguage_, title));
    OPENFILENAMEW dialog{sizeof(OPENFILENAMEW)};
    dialog.hwndOwner = window_;
    dialog.lpstrTitle = localizedTitle.c_str();
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&dialog) ? std::filesystem::path(path.data()) : std::filesystem::path{};
}

std::filesystem::path Application::SaveFileDialog(const std::string_view title,
                                                   const wchar_t* filter,
                                                   const std::filesystem::path& initial) {
    std::array<wchar_t, 32768> path{};
    const std::wstring localizedTitle = Wide(Translate(uiLanguage_, title));
    if (!initial.empty()) wcsncpy_s(path.data(), path.size(), initial.c_str(), _TRUNCATE);
    OPENFILENAMEW dialog{sizeof(OPENFILENAMEW)};
    dialog.hwndOwner = window_;
    dialog.lpstrTitle = localizedTitle.c_str();
    dialog.lpstrFilter = filter;
    dialog.lpstrDefExt = L"png";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetSaveFileNameW(&dialog) ? std::filesystem::path(path.data()) : std::filesystem::path{};
}

std::filesystem::path Application::CreateSessionDirectory() const {
    std::error_code error;
    const auto temp = std::filesystem::temp_directory_path(error);
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return temp / (L"CodexTex-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(ticks));
}

} // namespace codextex
