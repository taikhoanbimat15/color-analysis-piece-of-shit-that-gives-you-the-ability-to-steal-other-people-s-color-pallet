#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>
#include <wincodec.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mfobjects.h>
#include <propidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <mutex>
#include <numbers>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr wchar_t kWindowClassName[] = L"VideoColorCylinderWindow";
constexpr UINT kOpenVideoMessage = WM_APP + 1;
constexpr UINT kAnalysisDoneMessage = WM_APP + 2;
constexpr UINT_PTR kRefreshTimerId = 1001;
constexpr UINT kRefreshTimerMs = 100;
constexpr int kOpenMediaButtonId = 1001;
constexpr int kParticleSliderId = 2001;
constexpr int kFrequencySliderId = 2002;
constexpr int kParticleSliderMin = 25;
constexpr int kParticleSliderMax = 500;
constexpr int kParticleSliderDefault = 100;
constexpr int kFrequencySliderMin = 0;
constexpr int kFrequencySliderMax = 300;
constexpr int kFrequencySliderDefault = 150;
constexpr int kAnalysisAllFramesRadioId = 3001;
constexpr int kAnalysisEverySecondsRadioId = 3002;
constexpr int kAnalysisFrameCountRadioId = 3003;
constexpr int kAnalysisSecondsEditId = 3004;
constexpr int kAnalysisFrameCountEditId = 3005;
constexpr int kAnalysisOkButtonId = 3006;
constexpr int kAnalysisCancelButtonId = 3007;
constexpr wchar_t kAnalysisDialogClassName[] = L"VideoColorAnalysisOptionsWindow";

constexpr int kHueBins = 72;
constexpr int kSaturationBins = 12;
constexpr int kBrightnessBins = 20;
constexpr int kTotalBins = kHueBins * kSaturationBins * kBrightnessBins;
constexpr int kWireSegments = 72;

template <typename T>
class ComPtr {
public:
    ComPtr() = default;

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    ~ComPtr() {
        reset();
    }

    T* get() const {
        return ptr_;
    }

    T** put() {
        reset();
        return &ptr_;
    }

    T* operator->() const {
        return ptr_;
    }

    explicit operator bool() const {
        return ptr_ != nullptr;
    }

    void reset(T* value = nullptr) {
        if (ptr_ != nullptr) {
            ptr_->Release();
        }
        ptr_ = value;
    }

    T* detach() {
        T* value = ptr_;
        ptr_ = nullptr;
        return value;
    }

    template <typename U>
    HRESULT as(ComPtr<U>& other) const {
        if (!ptr_) {
            return E_POINTER;
        }
        return ptr_->QueryInterface(__uuidof(U), reinterpret_cast<void**>(other.put()));
    }

private:
    T* ptr_ = nullptr;
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct GraphPoint {
    Vec3 position;
    COLORREF color = RGB(255, 255, 255);
    float drawRadius = 2.0f;
    float depthWeight = 0.0f;
    std::uint64_t count = 0;
};

struct ProjectedPoint {
    float x = 0.0f;
    float y = 0.0f;
    float depth = 0.0f;
    float radius = 0.0f;
    COLORREF color = RGB(255, 255, 255);
    bool visible = false;
};

struct AnalysisResult {
    std::wstring filePath;
    std::vector<GraphPoint> points;
    std::uint64_t totalPixels = 0;
    std::uint64_t framesProcessed = 0;
    std::uint64_t estimatedFrames = 0;
    std::uint64_t maxBinCount = 0;
    std::uint64_t duration100ns = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double framesPerSecond = 0.0;
};

enum class VideoAnalysisMode {
    AllFrames,
    EverySeconds,
    FrameCount,
};

struct VideoAnalysisOptions {
    VideoAnalysisMode mode = VideoAnalysisMode::AllFrames;
    double secondsInterval = 1.0;
    std::uint64_t requestedFrames = 100;
};

struct AppState {
    HWND hwnd = nullptr;
    HWND openMediaButton = nullptr;
    HWND particleSlider = nullptr;
    HWND frequencySlider = nullptr;
    mutable std::mutex mutex;
    std::thread worker;
    AnalysisResult result;
    std::wstring status = L"Click Open media to choose an image or video.";
    std::wstring lastError;
    std::wstring currentPath;

    std::atomic<bool> analyzing = false;
    std::atomic<bool> cancelRequested = false;
    std::atomic<std::uint64_t> progressFrames = 0;
    std::atomic<std::uint64_t> progressEstimate = 0;

    bool hasResult = false;
    float yaw = 0.95f;
    float pitch = 0.55f;
    float zoom = 1.0f;
    float particleScale = 1.0f;
    float frequencyScale = 1.5f;

    bool dragging = false;
    POINT lastMouse = {};
};

std::wstring TrimCopy(std::wstring text) {
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ' || text.back() == L'\t')) {
        text.pop_back();
    }

    std::size_t first = 0;
    while (first < text.size() && (text[first] == L' ' || text[first] == L'\t' || text[first] == L'\r' || text[first] == L'\n')) {
        ++first;
    }
    return text.substr(first);
}

std::wstring HrToString(HRESULT hr) {
    LPWSTR buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = FormatMessageW(
        flags,
        nullptr,
        static_cast<DWORD>(hr),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer),
        0,
        nullptr);

    std::wostringstream stream;
    stream << L"0x" << std::uppercase << std::hex << std::setw(8) << std::setfill(L'0')
           << static_cast<unsigned long>(hr);

    const std::wstring hexCode = stream.str();
    if (length == 0 || buffer == nullptr) {
        return hexCode;
    }

    std::wstring message(buffer, length);
    LocalFree(buffer);
    message = TrimCopy(message);
    if (message.empty()) {
        return hexCode;
    }
    return message + L" (" + hexCode + L")";
}

std::wstring BaseNameFromPath(const std::wstring& path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return path;
    }
    return path.substr(slash + 1);
}

std::wstring FormatInteger(std::uint64_t value) {
    std::wstring digits = std::to_wstring(value);
    for (int insertAt = static_cast<int>(digits.size()) - 3; insertAt > 0; insertAt -= 3) {
        digits.insert(static_cast<std::size_t>(insertAt), 1, L',');
    }
    return digits;
}

COLORREF HsvToColor(float hueDegrees, float saturation, float value) {
    const float chroma = value * saturation;
    const float hueSection = hueDegrees / 60.0f;
    const float x = chroma * (1.0f - std::fabs(std::fmod(hueSection, 2.0f) - 1.0f));

    float redPrime = 0.0f;
    float greenPrime = 0.0f;
    float bluePrime = 0.0f;

    if (hueSection >= 0.0f && hueSection < 1.0f) {
        redPrime = chroma;
        greenPrime = x;
    } else if (hueSection < 2.0f) {
        redPrime = x;
        greenPrime = chroma;
    } else if (hueSection < 3.0f) {
        greenPrime = chroma;
        bluePrime = x;
    } else if (hueSection < 4.0f) {
        greenPrime = x;
        bluePrime = chroma;
    } else if (hueSection < 5.0f) {
        redPrime = x;
        bluePrime = chroma;
    } else {
        redPrime = chroma;
        bluePrime = x;
    }

    const float match = value - chroma;
    const int red = std::clamp(static_cast<int>((redPrime + match) * 255.0f + 0.5f), 0, 255);
    const int green = std::clamp(static_cast<int>((greenPrime + match) * 255.0f + 0.5f), 0, 255);
    const int blue = std::clamp(static_cast<int>((bluePrime + match) * 255.0f + 0.5f), 0, 255);
    return RGB(red, green, blue);
}

void ResetView(AppState& state) {
    state.yaw = 0.95f;
    state.pitch = 0.55f;
    state.zoom = 1.0f;
}

void JoinWorkerIfNeeded(AppState& state) {
    if (state.worker.joinable()) {
        state.worker.join();
    }
}

std::wstring ToLowerCopy(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t value) {
        return static_cast<wchar_t>(std::towlower(value));
    });
    return text;
}

std::wstring ExtensionFromPath(const std::wstring& path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    const std::size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return L"";
    }
    return ToLowerCopy(path.substr(dot));
}

bool IsImageFile(const std::wstring& path) {
    const std::wstring extension = ExtensionFromPath(path);
    return extension == L".jpg" || extension == L".jpeg" || extension == L".png" || extension == L".bmp" ||
           extension == L".gif" || extension == L".tif" || extension == L".tiff" || extension == L".webp";
}

bool IsVideoFile(const std::wstring& path) {
    return !IsImageFile(path);
}

double ReadPositiveDouble(HWND edit, double fallback) {
    std::array<wchar_t, 64> buffer = {};
    GetWindowTextW(edit, buffer.data(), static_cast<int>(buffer.size()));

    wchar_t* end = nullptr;
    const double value = std::wcstod(buffer.data(), &end);
    if (end == buffer.data() || value <= 0.0 || !std::isfinite(value)) {
        return fallback;
    }
    return value;
}

std::uint64_t ReadPositiveInteger(HWND edit, std::uint64_t fallback) {
    std::array<wchar_t, 64> buffer = {};
    GetWindowTextW(edit, buffer.data(), static_cast<int>(buffer.size()));

    wchar_t* end = nullptr;
    const unsigned long long value = std::wcstoull(buffer.data(), &end, 10);
    if (end == buffer.data() || value == 0) {
        return fallback;
    }
    return static_cast<std::uint64_t>(value);
}

void SetChildFont(HWND parent, HFONT font) {
    for (HWND child = GetWindow(parent, GW_CHILD); child != nullptr; child = GetWindow(child, GW_HWNDNEXT)) {
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
}

void UpdateAnalysisDialogEnabled(HWND hwnd) {
    const bool everySeconds =
        SendDlgItemMessageW(hwnd, kAnalysisEverySecondsRadioId, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool frameCount =
        SendDlgItemMessageW(hwnd, kAnalysisFrameCountRadioId, BM_GETCHECK, 0, 0) == BST_CHECKED;

    EnableWindow(GetDlgItem(hwnd, kAnalysisSecondsEditId), everySeconds);
    EnableWindow(GetDlgItem(hwnd, kAnalysisFrameCountEditId), frameCount);
}

struct AnalysisDialogState {
    VideoAnalysisOptions options;
    bool accepted = false;
    bool done = false;
    HFONT font = nullptr;
};

LRESULT CALLBACK AnalysisDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    AnalysisDialogState* state = reinterpret_cast<AnalysisDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (message) {
    case WM_NCCREATE: {
        CREATESTRUCTW* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }

    case WM_CREATE: {
        state = reinterpret_cast<AnalysisDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        state->font = CreateFontW(18,
                                  0,
                                  0,
                                  0,
                                  FW_NORMAL,
                                  FALSE,
                                  FALSE,
                                  FALSE,
                                  DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS,
                                  CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY,
                                  VARIABLE_PITCH,
                                  L"Segoe UI");

        CreateWindowExW(0, L"STATIC", L"Video color analysis", WS_CHILD | WS_VISIBLE, 18, 16, 320, 24, hwnd, nullptr, nullptr, nullptr);
        CreateWindowExW(0,
                        L"BUTTON",
                        L"Analyze every frame",
                        WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP,
                        22,
                        54,
                        260,
                        24,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisAllFramesRadioId)),
                        nullptr,
                        nullptr);
        CreateWindowExW(0,
                        L"BUTTON",
                        L"Analyze 1 frame every",
                        WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
                        22,
                        88,
                        190,
                        24,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisEverySecondsRadioId)),
                        nullptr,
                        nullptr);
        CreateWindowExW(WS_EX_CLIENTEDGE,
                        L"EDIT",
                        L"1.0",
                        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                        214,
                        86,
                        72,
                        26,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisSecondsEditId)),
                        nullptr,
                        nullptr);
        CreateWindowExW(0, L"STATIC", L"seconds", WS_CHILD | WS_VISIBLE, 294, 90, 80, 22, hwnd, nullptr, nullptr, nullptr);
        CreateWindowExW(0,
                        L"BUTTON",
                        L"Analyze this many frames",
                        WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
                        22,
                        122,
                        200,
                        24,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisFrameCountRadioId)),
                        nullptr,
                        nullptr);
        CreateWindowExW(WS_EX_CLIENTEDGE,
                        L"EDIT",
                        L"100",
                        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_NUMBER,
                        232,
                        120,
                        88,
                        26,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisFrameCountEditId)),
                        nullptr,
                        nullptr);
        CreateWindowExW(0,
                        L"BUTTON",
                        L"Analyze",
                        WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                        178,
                        168,
                        96,
                        30,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisOkButtonId)),
                        nullptr,
                        nullptr);
        CreateWindowExW(0,
                        L"BUTTON",
                        L"Cancel",
                        WS_CHILD | WS_VISIBLE,
                        286,
                        168,
                        96,
                        30,
                        hwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAnalysisCancelButtonId)),
                        nullptr,
                        nullptr);

        if (state->font) {
            SetChildFont(hwnd, state->font);
        }
        SendDlgItemMessageW(hwnd, kAnalysisAllFramesRadioId, BM_SETCHECK, BST_CHECKED, 0);
        UpdateAnalysisDialogEnabled(hwnd);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kAnalysisAllFramesRadioId:
        case kAnalysisEverySecondsRadioId:
        case kAnalysisFrameCountRadioId:
            UpdateAnalysisDialogEnabled(hwnd);
            return 0;

        case kAnalysisOkButtonId:
        case IDOK:
            if (state) {
                if (SendDlgItemMessageW(hwnd, kAnalysisEverySecondsRadioId, BM_GETCHECK, 0, 0) == BST_CHECKED) {
                    state->options.mode = VideoAnalysisMode::EverySeconds;
                    state->options.secondsInterval =
                        ReadPositiveDouble(GetDlgItem(hwnd, kAnalysisSecondsEditId), 1.0);
                } else if (SendDlgItemMessageW(hwnd, kAnalysisFrameCountRadioId, BM_GETCHECK, 0, 0) == BST_CHECKED) {
                    state->options.mode = VideoAnalysisMode::FrameCount;
                    state->options.requestedFrames =
                        ReadPositiveInteger(GetDlgItem(hwnd, kAnalysisFrameCountEditId), 100);
                } else {
                    state->options.mode = VideoAnalysisMode::AllFrames;
                }
                state->accepted = true;
                state->done = true;
            }
            DestroyWindow(hwnd);
            return 0;

        case kAnalysisCancelButtonId:
        case IDCANCEL:
            if (state) {
                state->accepted = false;
                state->done = true;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_CLOSE:
        if (state) {
            state->accepted = false;
            state->done = true;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (state && state->font) {
            DeleteObject(state->font);
            state->font = nullptr;
        }
        return 0;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool ChooseVideoAnalysisOptions(HWND owner, VideoAnalysisOptions& options) {
    static bool classRegistered = false;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!classRegistered) {
        WNDCLASSEXW windowClass = {};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = AnalysisDialogProc;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        windowClass.lpszClassName = kAnalysisDialogClassName;
        if (!RegisterClassExW(&windowClass)) {
            return true;
        }
        classRegistered = true;
    }

    AnalysisDialogState dialogState;
    dialogState.options = options;

    RECT ownerRect = {};
    GetWindowRect(owner, &ownerRect);
    const int width = 420;
    const int height = 250;
    const int left = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
    const int top = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - height) / 2;

    HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                  kAnalysisDialogClassName,
                                  L"Video Color Analysis",
                                  WS_CAPTION | WS_POPUP | WS_SYSMENU,
                                  left,
                                  top,
                                  width,
                                  height,
                                  owner,
                                  nullptr,
                                  instance,
                                  &dialogState);
    if (!dialog) {
        return true;
    }

    EnableWindow(owner, FALSE);
    ShowWindow(dialog, SW_SHOW);
    UpdateWindow(dialog);

    MSG message = {};
    while (!dialogState.done && GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dialog, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    EnableWindow(owner, TRUE);
    SetActiveWindow(owner);

    if (dialogState.accepted) {
        options = dialogState.options;
    }
    return dialogState.accepted;
}

std::wstring OpenMediaDialog(HWND owner) {
    std::array<wchar_t, 32768> buffer = {};

    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFile = buffer.data();
    dialog.nMaxFile = static_cast<DWORD>(buffer.size());
    dialog.lpstrFilter =
        L"Media Files\0*.mp4;*.avi;*.mov;*.mkv;*.wmv;*.m4v;*.webm;*.mpeg;*.mpg;*.mts;*.m2ts;"
        L"*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff;*.webp\0"
        L"Video Files\0*.mp4;*.avi;*.mov;*.mkv;*.wmv;*.m4v;*.webm;*.mpeg;*.mpg;*.mts;*.m2ts\0"
        L"Image Files\0*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff;*.webp\0"
        L"All Files\0*.*\0";
    dialog.nFilterIndex = 1;
    dialog.lpstrTitle = L"Choose Media";
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;

    if (!GetOpenFileNameW(&dialog)) {
        return L"";
    }
    return std::wstring(buffer.data());
}

void LayoutControls(AppState& state, const RECT& clientRect) {
    const int width = clientRect.right - clientRect.left;
    const int sliderWidth = std::clamp(width - 340, 180, 360);
    const int sliderLeft = 154;
    const int particleTop = static_cast<int>(std::max<LONG>(0, clientRect.bottom - 84));
    const int frequencyTop = static_cast<int>(std::max<LONG>(0, clientRect.bottom - 56));

    if (state.openMediaButton) {
        const int buttonWidth = 132;
        const int buttonHeight = 32;
        const int buttonLeft = std::max(24, width - buttonWidth - 24);
        MoveWindow(state.openMediaButton, buttonLeft, 24, buttonWidth, buttonHeight, TRUE);
    }
    if (state.particleSlider) {
        MoveWindow(state.particleSlider, sliderLeft, particleTop, sliderWidth, 30, TRUE);
    }
    if (state.frequencySlider) {
        MoveWindow(state.frequencySlider, sliderLeft, frequencyTop, sliderWidth, 30, TRUE);
    }
}

Vec3 RotatePoint(Vec3 point, float yaw, float pitch) {
    const float cosYaw = std::cos(yaw);
    const float sinYaw = std::sin(yaw);
    const float yawX = point.x * cosYaw + point.z * sinYaw;
    const float yawZ = -point.x * sinYaw + point.z * cosYaw;

    const float cosPitch = std::cos(pitch);
    const float sinPitch = std::sin(pitch);
    const float pitchY = point.y * cosPitch - yawZ * sinPitch;
    const float pitchZ = point.y * sinPitch + yawZ * cosPitch;
    return {yawX, pitchY, pitchZ};
}

ProjectedPoint ProjectPoint(const Vec3& point, float yaw, float pitch, float zoom, const RECT& graphRect) {
    constexpr float cameraDistance = 4.0f;
    constexpr float nearPlane = 0.1f;

    const Vec3 rotated = RotatePoint(point, yaw, pitch);
    const float depth = cameraDistance - rotated.z;
    if (depth <= nearPlane) {
        return {};
    }

    const float width = static_cast<float>(graphRect.right - graphRect.left);
    const float height = static_cast<float>(graphRect.bottom - graphRect.top);
    const float scale = std::min(width, height) * 0.34f * zoom;
    const float centerX = graphRect.left + width * 0.5f;
    const float centerY = graphRect.top + height * 0.56f;

    ProjectedPoint projected;
    projected.x = centerX + (rotated.x * scale) / depth;
    projected.y = centerY - (rotated.y * scale) / depth;
    projected.depth = rotated.z;
    projected.visible = true;
    return projected;
}

void DrawLine3D(HDC dc, const Vec3& a, const Vec3& b, float yaw, float pitch, float zoom, const RECT& rect) {
    const ProjectedPoint pa = ProjectPoint(a, yaw, pitch, zoom, rect);
    const ProjectedPoint pb = ProjectPoint(b, yaw, pitch, zoom, rect);
    if (!pa.visible || !pb.visible) {
        return;
    }
    MoveToEx(dc, static_cast<int>(std::lround(pa.x)), static_cast<int>(std::lround(pa.y)), nullptr);
    LineTo(dc, static_cast<int>(std::lround(pb.x)), static_cast<int>(std::lround(pb.y)));
}

void DrawCylinderWireframe(HDC dc, const RECT& graphRect, const AppState& state) {
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(90, 102, 126));
    HGDIOBJ oldPen = SelectObject(dc, pen);

    std::vector<Vec3> topPoints;
    std::vector<Vec3> bottomPoints;
    topPoints.reserve(kWireSegments + 1);
    bottomPoints.reserve(kWireSegments + 1);

    for (int index = 0; index <= kWireSegments; ++index) {
        const float angle = static_cast<float>(index) / static_cast<float>(kWireSegments) *
                            std::numbers::pi_v<float> * 2.0f;
        const float x = std::cos(angle);
        const float z = std::sin(angle);
        topPoints.push_back({x, 1.0f, z});
        bottomPoints.push_back({x, -1.0f, z});
    }

    for (int index = 1; index < static_cast<int>(topPoints.size()); ++index) {
        DrawLine3D(dc, topPoints[index - 1], topPoints[index], state.yaw, state.pitch, state.zoom, graphRect);
        DrawLine3D(dc, bottomPoints[index - 1], bottomPoints[index], state.yaw, state.pitch, state.zoom, graphRect);
    }

    for (int spoke = 0; spoke < 12; ++spoke) {
        const float angle = static_cast<float>(spoke) / 12.0f * std::numbers::pi_v<float> * 2.0f;
        const float x = std::cos(angle);
        const float z = std::sin(angle);
        DrawLine3D(dc, {x, -1.0f, z}, {x, 1.0f, z}, state.yaw, state.pitch, state.zoom, graphRect);
    }

    DrawLine3D(dc, {0.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, state.yaw, state.pitch, state.zoom, graphRect);

    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

void BuildGraphPoints(const std::vector<std::uint64_t>& histogram, AnalysisResult& result) {
    result.points.clear();
    if (result.maxBinCount == 0) {
        return;
    }

    result.points.reserve(kTotalBins);
    const float logMax = std::log(static_cast<float>(result.maxBinCount) + 1.0f);

    for (int hueIndex = 0; hueIndex < kHueBins; ++hueIndex) {
        for (int saturationIndex = 0; saturationIndex < kSaturationBins; ++saturationIndex) {
            for (int brightnessIndex = 0; brightnessIndex < kBrightnessBins; ++brightnessIndex) {
                const int flatIndex =
                    (hueIndex * kSaturationBins + saturationIndex) * kBrightnessBins + brightnessIndex;
                const std::uint64_t count = histogram[flatIndex];
                if (count == 0) {
                    continue;
                }

                const float hue = (static_cast<float>(hueIndex) + 0.5f) / static_cast<float>(kHueBins) * 360.0f;
                const float saturation =
                    (static_cast<float>(saturationIndex) + 0.5f) / static_cast<float>(kSaturationBins);
                const float brightness =
                    (static_cast<float>(brightnessIndex) + 0.5f) / static_cast<float>(kBrightnessBins);

                const float angle = hue * std::numbers::pi_v<float> / 180.0f;
                const float radius = saturation;
                const float height = brightness * 2.0f - 1.0f;
                const float normalizedWeight =
                    std::log(static_cast<float>(count) + 1.0f) / std::max(logMax, 0.0001f);

                GraphPoint point;
                point.position = {std::cos(angle) * radius, height, std::sin(angle) * radius};
                point.color = HsvToColor(hue, saturation, brightness);
                point.drawRadius = 1.5f + 8.0f * std::sqrt(normalizedWeight);
                point.depthWeight = normalizedWeight;
                point.count = count;
                result.points.push_back(point);
            }
        }
    }
}

void AccumulateRgb32Frame(const BYTE* firstRow,
                         LONG stride,
                         std::uint32_t width,
                         std::uint32_t height,
                         std::vector<std::uint64_t>& histogram,
                         AnalysisResult& result) {
    const BYTE* rowStart = firstRow;
    LONG workingStride = stride;

    if (workingStride < 0) {
        rowStart = firstRow + static_cast<std::ptrdiff_t>(height - 1) * (-workingStride);
    }

    for (std::uint32_t y = 0; y < height; ++y) {
        const BYTE* row = rowStart + static_cast<std::ptrdiff_t>(y) * workingStride;
        for (std::uint32_t x = 0; x < width; ++x) {
            const BYTE* pixel = row + static_cast<std::ptrdiff_t>(x) * 4;
            const std::uint8_t blue = pixel[0];
            const std::uint8_t green = pixel[1];
            const std::uint8_t red = pixel[2];

            const std::uint8_t maxRG = red > green ? red : green;
            const std::uint8_t maxValue = maxRG > blue ? maxRG : blue;
            const std::uint8_t minRG = red < green ? red : green;
            const std::uint8_t minValue = minRG < blue ? minRG : blue;
            const std::uint8_t delta = maxValue - minValue;

            float hueDegrees = 0.0f;
            if (delta != 0) {
                if (maxValue == red) {
                    hueDegrees = 60.0f * (static_cast<float>(green) - static_cast<float>(blue)) /
                                 static_cast<float>(delta);
                    if (hueDegrees < 0.0f) {
                        hueDegrees += 360.0f;
                    }
                } else if (maxValue == green) {
                    hueDegrees = 60.0f * ((static_cast<float>(blue) - static_cast<float>(red)) /
                                          static_cast<float>(delta) +
                                          2.0f);
                } else {
                    hueDegrees = 60.0f * ((static_cast<float>(red) - static_cast<float>(green)) /
                                          static_cast<float>(delta) +
                                          4.0f);
                }
            }

            int hueIndex = static_cast<int>(hueDegrees / 360.0f * static_cast<float>(kHueBins));
            if (hueIndex >= kHueBins) {
                hueIndex = 0;
            }

            int saturationIndex = 0;
            if (maxValue != 0) {
                saturationIndex =
                    (static_cast<int>(delta) * (kSaturationBins - 1) + maxValue / 2) / maxValue;
            }

            const int brightnessIndex =
                (static_cast<int>(maxValue) * (kBrightnessBins - 1) + 127) / 255;

            const int flatIndex =
                (hueIndex * kSaturationBins + saturationIndex) * kBrightnessBins + brightnessIndex;

            const std::uint64_t newCount = ++histogram[flatIndex];
            if (newCount > result.maxBinCount) {
                result.maxBinCount = newCount;
            }
        }
    }

    result.totalPixels += static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
}

bool ConfigureSourceReader(IMFSourceReader* reader,
                           std::uint32_t& width,
                           std::uint32_t& height,
                           double& fps,
                           std::uint64_t& duration100ns,
                           std::uint64_t& estimatedFrames,
                           std::wstring& error) {
    ComPtr<IMFMediaType> requestedType;
    HRESULT hr = MFCreateMediaType(requestedType.put());
    if (FAILED(hr)) {
        error = L"Could not create the RGB output format: " + HrToString(hr);
        return false;
    }

    hr = requestedType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (FAILED(hr)) {
        error = L"Could not set the media type major GUID: " + HrToString(hr);
        return false;
    }

    hr = requestedType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(hr)) {
        error = L"Could not request RGB32 output: " + HrToString(hr);
        return false;
    }

    hr = reader->SetCurrentMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, requestedType.get());
    if (FAILED(hr)) {
        error = L"Could not switch the decoder to RGB32: " + HrToString(hr);
        return false;
    }

    ComPtr<IMFMediaType> currentType;
    hr = reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), currentType.put());
    if (FAILED(hr)) {
        error = L"Could not query the current video format: " + HrToString(hr);
        return false;
    }

    hr = MFGetAttributeSize(currentType.get(), MF_MT_FRAME_SIZE, &width, &height);
    if (FAILED(hr)) {
        error = L"Could not read the decoded frame size: " + HrToString(hr);
        return false;
    }

    UINT32 fpsNumerator = 0;
    UINT32 fpsDenominator = 1;
    if (SUCCEEDED(MFGetAttributeRatio(currentType.get(), MF_MT_FRAME_RATE, &fpsNumerator, &fpsDenominator)) &&
        fpsNumerator != 0 && fpsDenominator != 0) {
        fps = static_cast<double>(fpsNumerator) / static_cast<double>(fpsDenominator);
    } else {
        fps = 0.0;
    }

    PROPVARIANT durationVariant;
    PropVariantInit(&durationVariant);
    hr = reader->GetPresentationAttribute(
        static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &durationVariant);
    if (SUCCEEDED(hr) && durationVariant.vt == VT_UI8) {
        duration100ns = durationVariant.uhVal.QuadPart;
    } else {
        duration100ns = 0;
    }
    PropVariantClear(&durationVariant);

    if (duration100ns != 0 && fps > 0.0) {
        estimatedFrames =
            static_cast<std::uint64_t>((static_cast<long double>(duration100ns) / 10000000.0L) * fps + 0.5L);
    } else {
        estimatedFrames = 0;
    }

    return true;
}

std::uint64_t TargetFrameIndex(std::uint64_t selectedIndex,
                               std::uint64_t selectedCount,
                               std::uint64_t totalFrames) {
    if (selectedCount <= 1 || totalFrames <= 1) {
        return 0;
    }

    const long double numerator =
        static_cast<long double>(selectedIndex) * static_cast<long double>(totalFrames - 1);
    const long double denominator = static_cast<long double>(selectedCount - 1);
    return static_cast<std::uint64_t>(std::llround(numerator / denominator));
}

bool AnalyzeVideoFile(const std::wstring& path,
                      const VideoAnalysisOptions& options,
                      AppState& state,
                      AnalysisResult& result,
                      std::wstring& error) {
    result = {};
    result.filePath = path;

    std::vector<std::uint64_t> histogram(kTotalBins, 0);

    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateAttributes(attributes.put(), 2);
    if (FAILED(hr)) {
        error = L"Could not create the Media Foundation reader attributes: " + HrToString(hr);
        return false;
    }

    hr = attributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (FAILED(hr)) {
        error = L"Could not enable video processing: " + HrToString(hr);
        return false;
    }

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromURL(path.c_str(), attributes.get(), reader.put());
    if (FAILED(hr)) {
        error = L"Could not open the video file: " + HrToString(hr);
        return false;
    }

    if (!ConfigureSourceReader(reader.get(),
                               result.width,
                               result.height,
                               result.framesPerSecond,
                               result.duration100ns,
                               result.estimatedFrames,
                               error)) {
        return false;
    }

    std::uint64_t framesToAnalyzeEstimate = result.estimatedFrames;
    if (options.mode == VideoAnalysisMode::FrameCount) {
        if (result.estimatedFrames != 0 && options.requestedFrames > result.estimatedFrames) {
            error = L"the video only has " + FormatInteger(result.estimatedFrames) + L" frames";
            return false;
        }
        framesToAnalyzeEstimate = options.requestedFrames;
    } else if (options.mode == VideoAnalysisMode::EverySeconds) {
        if (result.duration100ns != 0) {
            const long double durationSeconds = static_cast<long double>(result.duration100ns) / 10000000.0L;
            framesToAnalyzeEstimate =
                static_cast<std::uint64_t>(std::floor(durationSeconds / options.secondsInterval)) + 1ULL;
            if (result.estimatedFrames != 0) {
                framesToAnalyzeEstimate = std::min(framesToAnalyzeEstimate, result.estimatedFrames);
            }
        } else {
            framesToAnalyzeEstimate = 0;
        }
    }
    state.progressEstimate.store(framesToAnalyzeEstimate);

    std::uint64_t decodedFrameIndex = 0;
    std::uint64_t nextSelectedFrame = 0;
    LONGLONG nextSelectedTimestamp = 0;
    const LONGLONG timestampStep =
        options.mode == VideoAnalysisMode::EverySeconds
            ? static_cast<LONGLONG>(std::llround(options.secondsInterval * 10000000.0))
            : 0;

    while (!state.cancelRequested.load()) {
        DWORD streamIndex = 0;
        DWORD streamFlags = 0;
        LONGLONG timestamp = 0;
        ComPtr<IMFSample> sample;

        hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                0,
                                &streamIndex,
                                &streamFlags,
                                &timestamp,
                                sample.put());
        if (FAILED(hr)) {
            error = L"Could not read a frame from the decoder: " + HrToString(hr);
            return false;
        }

        (void)streamIndex;

        if ((streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
            break;
        }

        if ((streamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
            if (!ConfigureSourceReader(reader.get(),
                                       result.width,
                                       result.height,
                                       result.framesPerSecond,
                                       result.duration100ns,
                                       result.estimatedFrames,
                                       error)) {
                return false;
            }
            state.progressEstimate.store(framesToAnalyzeEstimate);
        }

        if (!sample) {
            ++decodedFrameIndex;
            continue;
        }

        bool shouldAnalyzeFrame = true;
        if (options.mode == VideoAnalysisMode::EverySeconds) {
            shouldAnalyzeFrame = timestamp >= nextSelectedTimestamp;
            if (shouldAnalyzeFrame) {
                nextSelectedTimestamp += std::max<LONGLONG>(timestampStep, 1);
            }
        } else if (options.mode == VideoAnalysisMode::FrameCount && result.estimatedFrames != 0) {
            shouldAnalyzeFrame = result.framesProcessed < options.requestedFrames &&
                                 decodedFrameIndex == nextSelectedFrame;
            if (shouldAnalyzeFrame) {
                ++result.framesProcessed;
                state.progressFrames.store(result.framesProcessed);
                nextSelectedFrame =
                    TargetFrameIndex(result.framesProcessed, options.requestedFrames, result.estimatedFrames);
            }
        }

        if (!shouldAnalyzeFrame) {
            ++decodedFrameIndex;
            continue;
        }

        ComPtr<IMFMediaBuffer> mediaBuffer;
        hr = sample->ConvertToContiguousBuffer(mediaBuffer.put());
        if (FAILED(hr)) {
            error = L"Could not access the decoded frame buffer: " + HrToString(hr);
            return false;
        }

        ComPtr<IMF2DBuffer> buffer2d;
        if (SUCCEEDED(mediaBuffer.as(buffer2d))) {
            BYTE* scanline0 = nullptr;
            LONG stride = 0;
            hr = buffer2d->Lock2D(&scanline0, &stride);
            if (FAILED(hr)) {
                error = L"Could not lock the 2D frame buffer: " + HrToString(hr);
                return false;
            }

            AccumulateRgb32Frame(scanline0, stride, result.width, result.height, histogram, result);
            buffer2d->Unlock2D();
        } else {
            BYTE* buffer = nullptr;
            DWORD maxLength = 0;
            DWORD currentLength = 0;
            hr = mediaBuffer->Lock(&buffer, &maxLength, &currentLength);
            if (FAILED(hr)) {
                error = L"Could not lock the frame data: " + HrToString(hr);
                return false;
            }

            (void)maxLength;

            const std::uint64_t expectedBytes =
                static_cast<std::uint64_t>(result.width) * static_cast<std::uint64_t>(result.height) * 4ULL;

            if (currentLength < expectedBytes) {
                mediaBuffer->Unlock();
                error = L"The decoder returned a frame smaller than expected.";
                return false;
            }

            const std::uint64_t candidateStride =
                result.height != 0 ? static_cast<std::uint64_t>(currentLength) / result.height
                                   : static_cast<std::uint64_t>(result.width) * 4ULL;
            const std::uint64_t minStride = static_cast<std::uint64_t>(result.width) * 4ULL;
            const std::uint64_t safeStride64 = std::max(candidateStride, minStride);
            const LONG safeStride = static_cast<LONG>(
                std::min(safeStride64, static_cast<std::uint64_t>(std::numeric_limits<LONG>::max())));

            AccumulateRgb32Frame(buffer, safeStride, result.width, result.height, histogram, result);
            mediaBuffer->Unlock();
        }

        if (options.mode != VideoAnalysisMode::FrameCount || result.estimatedFrames == 0) {
            ++result.framesProcessed;
            state.progressFrames.store(result.framesProcessed);
        }
        ++decodedFrameIndex;

        if (options.mode == VideoAnalysisMode::FrameCount && result.framesProcessed >= options.requestedFrames) {
            break;
        }
    }

    if (state.cancelRequested.load()) {
        error = L"Analysis canceled.";
        return false;
    }

    BuildGraphPoints(histogram, result);
    return true;
}

bool AnalyzeImageFile(const std::wstring& path, AppState& state, AnalysisResult& result, std::wstring& error) {
    result = {};
    result.filePath = path;
    result.estimatedFrames = 1;
    state.progressEstimate.store(1);

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put()));
    if (FAILED(hr)) {
        error = L"Could not create the image decoder factory: " + HrToString(hr);
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put());
    if (FAILED(hr)) {
        error = L"Could not open the image file: " + HrToString(hr);
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.put());
    if (FAILED(hr)) {
        error = L"Could not read the first image frame: " + HrToString(hr);
        return false;
    }

    UINT width = 0;
    UINT height = 0;
    hr = frame->GetSize(&width, &height);
    if (FAILED(hr) || width == 0 || height == 0) {
        error = FAILED(hr) ? L"Could not read the image size: " + HrToString(hr) : L"The image has no pixels.";
        return false;
    }

    if (width > static_cast<UINT>(std::numeric_limits<std::uint32_t>::max()) ||
        height > static_cast<UINT>(std::numeric_limits<std::uint32_t>::max())) {
        error = L"The image is too large to analyze.";
        return false;
    }

    const std::uint64_t stride64 = static_cast<std::uint64_t>(width) * 4ULL;
    const std::uint64_t byteCount64 = stride64 * static_cast<std::uint64_t>(height);
    if (stride64 > static_cast<std::uint64_t>(std::numeric_limits<UINT>::max()) ||
        byteCount64 > static_cast<std::uint64_t>(std::numeric_limits<UINT>::max()) ||
        byteCount64 > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        error = L"The image is too large to decode into memory.";
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.put());
    if (FAILED(hr)) {
        error = L"Could not create the image format converter: " + HrToString(hr);
        return false;
    }

    hr = converter->Initialize(frame.get(),
                               GUID_WICPixelFormat32bppBGRA,
                               WICBitmapDitherTypeNone,
                               nullptr,
                               0.0,
                               WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        error = L"Could not convert the image to BGRA pixels: " + HrToString(hr);
        return false;
    }

    std::vector<BYTE> pixels(static_cast<std::size_t>(byteCount64));
    hr = converter->CopyPixels(
        nullptr, static_cast<UINT>(stride64), static_cast<UINT>(byteCount64), pixels.data());
    if (FAILED(hr)) {
        error = L"Could not copy the decoded image pixels: " + HrToString(hr);
        return false;
    }

    std::vector<std::uint64_t> histogram(kTotalBins, 0);
    result.width = static_cast<std::uint32_t>(width);
    result.height = static_cast<std::uint32_t>(height);
    AccumulateRgb32Frame(pixels.data(), static_cast<LONG>(stride64), result.width, result.height, histogram, result);
    result.framesProcessed = 1;
    state.progressFrames.store(1);

    BuildGraphPoints(histogram, result);
    return true;
}

bool AnalyzeMediaFile(const std::wstring& path,
                      const VideoAnalysisOptions& videoOptions,
                      AppState& state,
                      AnalysisResult& result,
                      std::wstring& error) {
    if (IsImageFile(path)) {
        return AnalyzeImageFile(path, state, result, error);
    }
    return AnalyzeVideoFile(path, videoOptions, state, result, error);
}

void BeginAnalysis(AppState& state, const std::wstring& path, VideoAnalysisOptions videoOptions = {}) {
    JoinWorkerIfNeeded(state);

    state.cancelRequested.store(false);
    state.analyzing.store(true);
    state.progressFrames.store(0);
    state.progressEstimate.store(0);

    {
        std::scoped_lock lock(state.mutex);
        state.currentPath = path;
        state.status = L"Analyzing " + BaseNameFromPath(path) + L"...";
        state.lastError.clear();
        state.hasResult = false;
        state.result = {};
    }

    state.worker = std::thread([&state, path, videoOptions]() {
        HRESULT initHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comReady = SUCCEEDED(initHr) || initHr == RPC_E_CHANGED_MODE;

        AnalysisResult result;
        std::wstring error;
        bool ok = false;

        if (!comReady) {
            error = L"Could not initialize COM on the worker thread: " + HrToString(initHr);
        } else {
            ok = AnalyzeMediaFile(path, videoOptions, state, result, error);
        }

        {
            std::scoped_lock lock(state.mutex);
            if (ok) {
                state.result = std::move(result);
                state.status = L"Loaded " + BaseNameFromPath(path) + L".";
                state.lastError.clear();
                state.hasResult = true;
            } else {
                state.status = (error == L"Analysis canceled.") ? error : L"Analysis failed.";
                state.lastError = error;
                state.hasResult = false;
                state.result = {};
            }
        }

        state.analyzing.store(false);
        PostMessageW(state.hwnd, kAnalysisDoneMessage, ok ? 1U : 0U, 0);

        if (SUCCEEDED(initHr)) {
            CoUninitialize();
        }
    });
}

void DrawHeader(HDC dc, const RECT& clientRect, const AppState& state) {
    RECT titleRect = clientRect;
    titleRect.left += 24;
    titleRect.top += 20;
    titleRect.right -= 24;
    titleRect.bottom = titleRect.top + 40;

    HFONT titleFont = CreateFontW(
        28,
        0,
        0,
        0,
        FW_SEMIBOLD,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        VARIABLE_PITCH,
        L"Segoe UI");

    HFONT bodyFont = CreateFontW(
        18,
        0,
        0,
        0,
        FW_NORMAL,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        VARIABLE_PITCH,
        L"Segoe UI");

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(233, 238, 246));

    HGDIOBJ oldFont = SelectObject(dc, titleFont);
    DrawTextW(dc, L"Video Color Cylinder", -1, &titleRect, DT_LEFT | DT_TOP | DT_SINGLELINE);

    RECT bodyRect = clientRect;
    bodyRect.left += 24;
    bodyRect.top = 64;
    bodyRect.right -= 24;
    bodyRect.bottom = bodyRect.top + 70;

    SelectObject(dc, bodyFont);

    std::wstring statusText;
    std::wstring errorText;
    std::wstring fileText;
    {
        std::scoped_lock lock(state.mutex);
        statusText = state.status;
        errorText = state.lastError;
        fileText = state.currentPath.empty() ? L"" : BaseNameFromPath(state.currentPath);
    }

    std::wstring primaryLine = statusText;
    if (!fileText.empty() && !state.analyzing.load()) {
        primaryLine += L"  File: " + fileText;
    }
    DrawTextW(dc, primaryLine.c_str(), -1, &bodyRect, DT_LEFT | DT_TOP | DT_WORDBREAK);

    if (!errorText.empty()) {
        RECT errorRect = bodyRect;
        errorRect.top += 24;
        SetTextColor(dc, RGB(255, 162, 162));
        DrawTextW(dc, errorText.c_str(), -1, &errorRect, DT_LEFT | DT_TOP | DT_WORDBREAK);
        SetTextColor(dc, RGB(233, 238, 246));
    }

    SelectObject(dc, oldFont);
    DeleteObject(bodyFont);
    DeleteObject(titleFont);
}

void DrawProgressCard(HDC dc, const RECT& rect, const AppState& state) {
    RECT cardRect = rect;
    cardRect.left += 24;
    cardRect.right -= 24;
    cardRect.top += 112;
    cardRect.bottom = cardRect.top + 72;

    HBRUSH cardBrush = CreateSolidBrush(RGB(32, 38, 52));
    FillRect(dc, &cardRect, cardBrush);
    DeleteObject(cardBrush);

    FrameRect(dc, &cardRect, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));

    const std::uint64_t frame = state.progressFrames.load();
    const std::uint64_t estimate = state.progressEstimate.load();

    std::wstring progressText = L"Analyzing frame " + FormatInteger(frame);
    if (estimate != 0) {
        progressText += L" of about " + FormatInteger(estimate);
    }

    RECT textRect = cardRect;
    textRect.left += 14;
    textRect.top += 12;
    textRect.right -= 14;
    textRect.bottom = textRect.top + 18;

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(239, 243, 249));
    DrawTextW(dc, progressText.c_str(), -1, &textRect, DT_LEFT | DT_TOP | DT_SINGLELINE);

    RECT barOuter = cardRect;
    barOuter.left += 14;
    barOuter.right -= 14;
    barOuter.top += 38;
    barOuter.bottom = barOuter.top + 18;

    HBRUSH outerBrush = CreateSolidBrush(RGB(17, 21, 30));
    FillRect(dc, &barOuter, outerBrush);
    DeleteObject(outerBrush);

    if (estimate != 0) {
        RECT barInner = barOuter;
        const double progress = std::clamp(static_cast<double>(frame) / static_cast<double>(estimate), 0.0, 1.0);
        barInner.right = barInner.left + static_cast<LONG>(std::lround(progress * (barOuter.right - barOuter.left)));
        HBRUSH innerBrush = CreateSolidBrush(RGB(99, 208, 174));
        FillRect(dc, &barInner, innerBrush);
        DeleteObject(innerBrush);
    }
}

void DrawLegend(HDC dc, const RECT& clientRect) {
    RECT legendRect = clientRect;
    legendRect.left += 24;
    legendRect.right -= 24;
    legendRect.bottom -= 12;
    legendRect.top = legendRect.bottom - 24;

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(186, 197, 216));

    const std::wstring legend =
        L"Angle = hue   Radius = saturation   Height = brightness   Dot size = frequency   "
        L"Controls: Open media, R reset, drag rotate, wheel zoom";
    DrawTextW(dc, legend.c_str(), -1, &legendRect, DT_LEFT | DT_TOP | DT_WORDBREAK);
}

void DrawParticleControls(HDC dc, const RECT& clientRect, const AppState& state) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(228, 234, 245));

    const auto drawRow = [&](LONG top, const wchar_t* label, float valueScale) {
        RECT labelRect = clientRect;
        labelRect.left += 24;
        labelRect.top = top;
        labelRect.right = labelRect.left + 128;
        labelRect.bottom = labelRect.top + 24;

        RECT valueRect = clientRect;
        valueRect.left = std::min(clientRect.right - 96, 530L);
        valueRect.top = top;
        valueRect.right = clientRect.right - 24;
        valueRect.bottom = valueRect.top + 24;

        DrawTextW(dc, label, -1, &labelRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        const int percent = std::max(0, static_cast<int>(std::lround(valueScale * 100.0f)));
        const std::wstring value = std::to_wstring(percent) + L"%";
        DrawTextW(dc, value.c_str(), -1, &valueRect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    };

    drawRow(std::max(0L, clientRect.bottom - 82), L"Particle size", state.particleScale);
    drawRow(std::max(0L, clientRect.bottom - 54), L"Frequency size", state.frequencyScale);
}

void DrawInfoCard(HDC dc, const RECT& graphRect, const AnalysisResult& result) {
    RECT infoRect = graphRect;
    infoRect.left += 14;
    infoRect.top += 14;
    infoRect.right = infoRect.left + 320;
    infoRect.bottom = infoRect.top + 110;

    HBRUSH brush = CreateSolidBrush(RGB(25, 29, 42));
    FillRect(dc, &infoRect, brush);
    DeleteObject(brush);
    FrameRect(dc, &infoRect, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));

    RECT textRect = infoRect;
    textRect.left += 12;
    textRect.top += 10;
    textRect.right -= 12;
    textRect.bottom -= 10;

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(228, 234, 245));

    std::wstring summary = L"Frames: " + FormatInteger(result.framesProcessed) + L"\n";
    summary += L"Resolution: " + FormatInteger(result.width) + L" x " + FormatInteger(result.height) + L"\n";
    summary += L"Pixels analyzed: " + FormatInteger(result.totalPixels) + L"\n";
    summary += L"Color bins shown: " + FormatInteger(result.points.size());

    DrawTextW(dc, summary.c_str(), -1, &textRect, DT_LEFT | DT_TOP | DT_WORDBREAK);
}

void DrawGraph(HDC dc, const RECT& clientRect, const AppState& state, const AnalysisResult& result) {
    RECT graphRect = clientRect;
    graphRect.left += 24;
    graphRect.right -= 24;
    graphRect.top += 128;
    graphRect.bottom -= 132;

    HBRUSH panelBrush = CreateSolidBrush(RGB(21, 25, 36));
    FillRect(dc, &graphRect, panelBrush);
    DeleteObject(panelBrush);

    HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(61, 72, 92));
    HGDIOBJ oldPen = SelectObject(dc, borderPen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    Rectangle(dc, graphRect.left, graphRect.top, graphRect.right, graphRect.bottom);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(borderPen);

    DrawCylinderWireframe(dc, graphRect, state);

    std::vector<ProjectedPoint> projectedPoints;
    projectedPoints.reserve(result.points.size());
    for (const GraphPoint& point : result.points) {
        ProjectedPoint projected = ProjectPoint(point.position, state.yaw, state.pitch, state.zoom, graphRect);
        if (!projected.visible) {
            continue;
        }
        const float frequencyRadius = 14.0f * std::pow(std::clamp(point.depthWeight, 0.0f, 1.0f), 0.62f) *
                                      state.frequencyScale;
        projected.radius = (1.0f + frequencyRadius) * state.particleScale;
        projected.color = point.color;
        projected.depth += point.depthWeight * 0.02f;
        projectedPoints.push_back(projected);
    }

    std::sort(projectedPoints.begin(), projectedPoints.end(), [](const ProjectedPoint& a, const ProjectedPoint& b) {
        return a.depth < b.depth;
    });

    HGDIOBJ oldBrushObj = SelectObject(dc, GetStockObject(DC_BRUSH));
    HGDIOBJ oldPenObj = SelectObject(dc, GetStockObject(DC_PEN));
    for (const ProjectedPoint& point : projectedPoints) {
        const int radius = std::max(1, static_cast<int>(std::lround(point.radius)));
        const int x = static_cast<int>(std::lround(point.x));
        const int y = static_cast<int>(std::lround(point.y));
        SetDCBrushColor(dc, point.color);
        SetDCPenColor(dc, point.color);
        Ellipse(dc, x - radius, y - radius, x + radius, y + radius);
    }
    SelectObject(dc, oldBrushObj);
    SelectObject(dc, oldPenObj);

    DrawInfoCard(dc, graphRect, result);
}

void DrawEmptyState(HDC dc, const RECT& clientRect) {
    RECT cardRect = clientRect;
    cardRect.left += 24;
    cardRect.right -= 24;
    cardRect.top += 128;
    cardRect.bottom -= 132;

    HBRUSH brush = CreateSolidBrush(RGB(21, 25, 36));
    FillRect(dc, &cardRect, brush);
    DeleteObject(brush);

    HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(61, 72, 92));
    HGDIOBJ oldPen = SelectObject(dc, borderPen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    Rectangle(dc, cardRect.left, cardRect.top, cardRect.right, cardRect.bottom);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(borderPen);

    RECT textRect = cardRect;
    textRect.left += 28;
    textRect.right -= 28;
    textRect.top += 28;
    textRect.bottom -= 28;

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(210, 219, 233));
    const std::wstring message =
        L"Choose an image or video and the app will analyze the pixels, convert the colors into HSV bins, "
        L"and display them inside a 3D cylinder.\n\n"
        L"Angle shows hue, radius shows saturation, and height shows brightness.";
    DrawTextW(dc, message.c_str(), -1, &textRect, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
}

void PaintWindow(HWND hwnd, AppState& state) {
    PAINTSTRUCT paint = {};
    HDC windowDc = BeginPaint(hwnd, &paint);

    RECT clientRect = {};
    GetClientRect(hwnd, &clientRect);

    const int width = clientRect.right - clientRect.left;
    const int height = clientRect.bottom - clientRect.top;

    HDC memoryDc = CreateCompatibleDC(windowDc);
    HBITMAP bitmap = CreateCompatibleBitmap(windowDc, width, height);
    HGDIOBJ oldBitmap = SelectObject(memoryDc, bitmap);

    HBRUSH background = CreateSolidBrush(RGB(12, 15, 22));
    FillRect(memoryDc, &clientRect, background);
    DeleteObject(background);

    DrawHeader(memoryDc, clientRect, state);

    AnalysisResult snapshot;
    bool hasResult = false;
    {
        std::scoped_lock lock(state.mutex);
        snapshot = state.result;
        hasResult = state.hasResult;
    }

    if (hasResult) {
        DrawGraph(memoryDc, clientRect, state, snapshot);
    } else {
        DrawEmptyState(memoryDc, clientRect);
    }

    if (state.analyzing.load()) {
        DrawProgressCard(memoryDc, clientRect, state);
    }

    DrawLegend(memoryDc, clientRect);
    DrawParticleControls(memoryDc, clientRect, state);

    BitBlt(windowDc, 0, 0, width, height, memoryDc, 0, 0, SRCCOPY);

    SelectObject(memoryDc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memoryDc);
    EndPaint(hwnd, &paint);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    AppState* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (message) {
    case WM_NCCREATE: {
        CREATESTRUCTW* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        AppState* createState = reinterpret_cast<AppState*>(create->lpCreateParams);
        createState->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(createState));
        return TRUE;
    }

    case WM_CREATE:
        SetTimer(hwnd, kRefreshTimerId, kRefreshTimerMs, nullptr);
        if (state) {
            state->openMediaButton = CreateWindowExW(0,
                                                     L"BUTTON",
                                                     L"Open media",
                                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                                     0,
                                                     0,
                                                     0,
                                                     0,
                                                     hwnd,
                                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOpenMediaButtonId)),
                                                     GetModuleHandleW(nullptr),
                                                     nullptr);
            if (state->openMediaButton) {
                SendMessageW(state->openMediaButton,
                             WM_SETFONT,
                             reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
                             TRUE);
            }
            state->particleSlider = CreateWindowExW(0,
                                                    TRACKBAR_CLASSW,
                                                    L"",
                                                    WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
                                                    0,
                                                    0,
                                                    0,
                                                    0,
                                                    hwnd,
                                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kParticleSliderId)),
                                                    GetModuleHandleW(nullptr),
                                                    nullptr);
            if (state->particleSlider) {
                SendMessageW(state->particleSlider, TBM_SETRANGE, TRUE, MAKELPARAM(kParticleSliderMin, kParticleSliderMax));
                SendMessageW(state->particleSlider, TBM_SETPOS, TRUE, kParticleSliderDefault);
                SendMessageW(state->particleSlider, TBM_SETTICFREQ, 25, 0);
                RECT clientRect = {};
                GetClientRect(hwnd, &clientRect);
                LayoutControls(*state, clientRect);
            }
            state->frequencySlider = CreateWindowExW(0,
                                                     TRACKBAR_CLASSW,
                                                     L"",
                                                     WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
                                                     0,
                                                     0,
                                                     0,
                                                     0,
                                                     hwnd,
                                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kFrequencySliderId)),
                                                     GetModuleHandleW(nullptr),
                                                     nullptr);
            if (state->frequencySlider) {
                SendMessageW(state->frequencySlider,
                             TBM_SETRANGE,
                             TRUE,
                             MAKELPARAM(kFrequencySliderMin, kFrequencySliderMax));
                SendMessageW(state->frequencySlider, TBM_SETPOS, TRUE, kFrequencySliderDefault);
                SendMessageW(state->frequencySlider, TBM_SETTICFREQ, 50, 0);
                RECT clientRect = {};
                GetClientRect(hwnd, &clientRect);
                LayoutControls(*state, clientRect);
            }
            RECT clientRect = {};
            GetClientRect(hwnd, &clientRect);
            LayoutControls(*state, clientRect);
        }
        return 0;

    case WM_SIZE:
        if (state) {
            RECT clientRect = {};
            GetClientRect(hwnd, &clientRect);
            LayoutControls(*state, clientRect);
        }
        return 0;

    case WM_TIMER:
        if (wParam == kRefreshTimerId && state && state->analyzing.load()) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_HSCROLL:
        if (state && reinterpret_cast<HWND>(lParam) == state->particleSlider) {
            const LRESULT position = SendMessageW(state->particleSlider, TBM_GETPOS, 0, 0);
            state->particleScale = std::clamp(static_cast<float>(position) / 100.0f,
                                              static_cast<float>(kParticleSliderMin) / 100.0f,
                                              static_cast<float>(kParticleSliderMax) / 100.0f);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (state && reinterpret_cast<HWND>(lParam) == state->frequencySlider) {
            const LRESULT position = SendMessageW(state->frequencySlider, TBM_GETPOS, 0, 0);
            state->frequencyScale = std::clamp(static_cast<float>(position) / 100.0f,
                                               static_cast<float>(kFrequencySliderMin) / 100.0f,
                                               static_cast<float>(kFrequencySliderMax) / 100.0f);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_COMMAND:
        if (LOWORD(wParam) == kOpenMediaButtonId) {
            PostMessageW(hwnd, kOpenVideoMessage, 0, 0);
            return 0;
        }
        break;

    case WM_KEYDOWN:
        if (!state) {
            return 0;
        }
        if (wParam == 'R') {
            ResetView(*state);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wParam == VK_ESCAPE) {
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_LBUTTONDOWN:
        if (state) {
            state->dragging = true;
            state->lastMouse.x = GET_X_LPARAM(lParam);
            state->lastMouse.y = GET_Y_LPARAM(lParam);
            SetCapture(hwnd);
        }
        return 0;

    case WM_MOUSEMOVE:
        if (state && state->dragging) {
            const POINT current{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const int dx = current.x - state->lastMouse.x;
            const int dy = current.y - state->lastMouse.y;
            state->lastMouse = current;
            state->yaw += static_cast<float>(dx) * 0.0125f;
            state->pitch = std::clamp(state->pitch + static_cast<float>(dy) * 0.0125f, -1.35f, 1.35f);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONUP:
        if (state) {
            state->dragging = false;
        }
        ReleaseCapture();
        return 0;

    case WM_MOUSEWHEEL:
        if (state) {
            const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta > 0) {
                state->zoom *= 1.1f;
            } else {
                state->zoom /= 1.1f;
            }
            state->zoom = std::clamp(state->zoom, 0.35f, 3.6f);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case kOpenVideoMessage:
        if (!state) {
            return 0;
        }
        if (state->analyzing.load()) {
            return 0;
        }
        if (state->openMediaButton) {
            EnableWindow(state->openMediaButton, FALSE);
        }
        {
            const std::wstring path = OpenMediaDialog(hwnd);
            if (!path.empty()) {
                VideoAnalysisOptions options;
                if (IsVideoFile(path) && !ChooseVideoAnalysisOptions(hwnd, options)) {
                    if (state->openMediaButton) {
                        EnableWindow(state->openMediaButton, TRUE);
                    }
                    return 0;
                }
                ResetView(*state);
                BeginAnalysis(*state, path, options);
                InvalidateRect(hwnd, nullptr, TRUE);
            }
        }
        if (state->openMediaButton && !state->analyzing.load()) {
            EnableWindow(state->openMediaButton, TRUE);
        }
        return 0;

    case kAnalysisDoneMessage:
        if (state) {
            JoinWorkerIfNeeded(*state);
            if (state->openMediaButton) {
                EnableWindow(state->openMediaButton, TRUE);
            }
            InvalidateRect(hwnd, nullptr, TRUE);
        }
        return 0;

    case WM_PAINT:
        if (state) {
            PaintWindow(hwnd, *state);
        }
        return 0;

    case WM_CLOSE:
        if (state) {
            state->cancelRequested.store(true);
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (state) {
            KillTimer(hwnd, kRefreshTimerId);
            state->cancelRequested.store(true);
            JoinWorkerIfNeeded(*state);
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    INITCOMMONCONTROLSEX commonControls = {};
    commonControls.dwSize = sizeof(commonControls);
    commonControls.dwICC = ICC_BAR_CLASSES;
    InitCommonControlsEx(&commonControls);

    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(comHr) && comHr != RPC_E_CHANGED_MODE) {
        MessageBoxW(nullptr,
                    (L"Could not initialize COM: " + HrToString(comHr)).c_str(),
                    L"Video Color Cylinder",
                    MB_ICONERROR | MB_OK);
        return 1;
    }

    HRESULT mfHr = MFStartup(MF_VERSION);
    if (FAILED(mfHr)) {
        MessageBoxW(nullptr,
                    (L"Could not start Media Foundation: " + HrToString(mfHr)).c_str(),
                    L"Video Color Cylinder",
                    MB_ICONERROR | MB_OK);
        if (SUCCEEDED(comHr)) {
            CoUninitialize();
        }
        return 1;
    }

    AppState state;

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    windowClass.lpszClassName = kWindowClassName;

    if (!RegisterClassExW(&windowClass)) {
        MessageBoxW(nullptr, L"Could not register the window class.", L"Video Color Cylinder", MB_ICONERROR | MB_OK);
        MFShutdown();
        if (SUCCEEDED(comHr)) {
            CoUninitialize();
        }
        return 1;
    }

    HWND hwnd = CreateWindowExW(0,
                                kWindowClassName,
                                L"Video Color Cylinder",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                CW_USEDEFAULT,
                                CW_USEDEFAULT,
                                1280,
                                860,
                                nullptr,
                                nullptr,
                                instance,
                                &state);

    if (!hwnd) {
        MessageBoxW(nullptr, L"Could not create the main window.", L"Video Color Cylinder", MB_ICONERROR | MB_OK);
        MFShutdown();
        if (SUCCEEDED(comHr)) {
            CoUninitialize();
        }
        return 1;
    }

    ShowWindow(hwnd, showCommand);
    UpdateWindow(hwnd);

    int argumentCount = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments != nullptr) {
        if (argumentCount > 1) {
            std::wstring path = arguments[1];
            if (!path.empty()) {
                VideoAnalysisOptions options;
                if (!IsVideoFile(path) || ChooseVideoAnalysisOptions(hwnd, options)) {
                    BeginAnalysis(state, path, options);
                }
            }
        }
        LocalFree(arguments);
    }

    MSG message = {};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    MFShutdown();
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
    return static_cast<int>(message.wParam);
}
