#include "ui/gallery_window.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/gdiplus_scope.h"
#include "core/image_buffer.h"
#include "core/log.h"
#include "core/record_args.h"
#include "core/storage.h"
#include "core/thumbnail_cache.h"
#include "core/ui_text.h"
#include "ui/ole_drag_drop.h"
#include "ui/theme.h"
#include "util/win_utils.h"

namespace pellic {

namespace {

constexpr wchar_t kGalleryWindowClass[] = L"Pellic_Gallery_Wnd";

constexpr int kWindowWidthDip = 538;
constexpr int kWindowHeightDip = 500;
constexpr int kWorkAreaMarginDip = 16;

constexpr int kHeaderHeightDip = 44;
constexpr int kHeaderPadLeftDip = 14;
constexpr int kHeaderPadRightDip = 10;
constexpr int kHeaderBtnWidthDip = 30;
constexpr int kHeaderBtnHeightDip = 28;
constexpr int kHeaderBtnGapDip = 4;

constexpr int kGridPadLeftDip = 12;
constexpr int kGridPadRightDip = 14;
constexpr int kGridPadTopDip = 12;
constexpr int kGridPadBottomDip = 12;
constexpr int kGridGapDip = 10;
constexpr int kCardColumns = 3;

constexpr int kCardRadiusDip = 8;
constexpr int kCardWellInsetDip = 5;
constexpr int kCardWellHeightDip = 98;
constexpr int kCardFooterHeightDip = 26;
constexpr int kCardTotalHeightDip = kCardWellInsetDip + kCardWellHeightDip + kCardFooterHeightDip;

constexpr int kScrollbarRightMarginDip = 4;
constexpr int kScrollbarWidthDip = 4;
constexpr int kScrollbarHoverWidthDip = 6;
constexpr int kScrollbarVertPadDip = 6;
constexpr int kScrollbarMinThumbDip = 28;

constexpr size_t kMaxCachedThumbnails = 36;
constexpr int kThumbPrefetchBufferCards = 6;

constexpr UINT_PTR kTimerAutoHide = 1;
constexpr UINT_PTR kTimerToast = 2;
constexpr UINT kLeaveAutoHideCapMs = 3500;
constexpr UINT kToastDurationMs = 1200;

// Posted by the thumbnail worker for every finished card (payload: ThumbnailLoadResult*).
constexpr UINT kMsgThumbnailReady = WM_APP + 20;

constexpr UINT kCmdEdit = 1001;
constexpr UINT kCmdCopyImage = 1002;
constexpr UINT kCmdShowInExplorer = 1003;
constexpr UINT kCmdDelete = 1004;

enum class HeaderButton {
    Capture = 0,
    OpenFolder = 1,
    Settings = 2,
    Pin = 3,
    Close = 4,
    Count = 5,
};

struct OleInitScope {
    HRESULT hr = E_FAIL;
    OleInitScope() noexcept : hr(::OleInitialize(nullptr)) {}
    ~OleInitScope() {
        if (hr == S_OK || hr == S_FALSE) {
            ::OleUninitialize();
        }
    }
    OleInitScope(const OleInitScope&) = delete;
    OleInitScope& operator=(const OleInitScope&) = delete;
};

struct CachedThumbnail {
    uint64_t modifiedTime = 0;
    uint64_t fileSize = 0;
    int maxWidth = 0;
    int maxHeight = 0;
    ImageBuffer buffer;
    bool failed = false;
};

bool PathsEqualInsensitive(const std::wstring& a, const std::wstring& b) noexcept {
    return a.size() == b.size() && ::_wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring FormatCaptureTimestamp(uint64_t fileTimeUtc) {
    if (fileTimeUtc == 0) {
        return L"--/-- --:--:--";
    }
    FILETIME ftUtc{};
    ftUtc.dwLowDateTime = static_cast<DWORD>(fileTimeUtc & 0xFFFFFFFFull);
    ftUtc.dwHighDateTime = static_cast<DWORD>((fileTimeUtc >> 32) & 0xFFFFFFFFull);

    FILETIME ftLocal{};
    SYSTEMTIME st{};
    if (!::FileTimeToLocalFileTime(&ftUtc, &ftLocal) ||
        !::FileTimeToSystemTime(&ftLocal, &st)) {
        return L"--/-- --:--:--";
    }

    wchar_t buf[32]{};
    std::swprintf(
        buf,
        std::size(buf),
        L"%02u/%02u %02u:%02u:%02u",
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond));
    return buf;
}

struct ThumbnailRequest {
    std::wstring path;
    uint64_t modifiedTime = 0;
    uint64_t fileSize = 0;
    int maxWidth = 0;
    int maxHeight = 0;
    bool isVideo = false;
};

struct ThumbnailLoadResult {
    uint32_t generation = 0;
    ThumbnailRequest request;
    ImageBuffer buffer;
};

std::atomic<uint32_t> g_thumbnailGenerationCounter{0};

// MP4 poster frames come from a helper process (`Pellic.exe --video-thumb`) so the resident
// tray never loads Media Foundation. The helper writes JPEGs into the temp folder; they are
// decoded here with WIC and deleted. One helper makes the posters of a whole batch.
constexpr size_t kMaxPosterBatch = 8;
constexpr DWORD kPosterHelperTimeoutMs = 15000;

bool IsMp4Request(const ThumbnailRequest& request) {
    return request.isVideo && std::filesystem::path(request.path).extension() == L".mp4";
}

// Helpers run inside one job object with KILL_ON_JOB_CLOSE, created on first use (no idle cost):
// when the tray exits, however it exits, the OS closes the handle and no helper is left behind.
HANDLE PosterHelperJob() noexcept {
    static HANDLE job = []() -> HANDLE {
        HANDLE h = ::CreateJobObjectW(nullptr, nullptr);
        if (h == nullptr) {
            return nullptr;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!::SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            ::CloseHandle(h);
            return nullptr;
        }
        return h;  // intentionally never closed: it lives as long as the tray
    }();
    return job;
}

// Posters that failed once this session are not retried on every gallery open or scroll.
std::mutex g_posterFailMutex;
std::unordered_set<std::wstring> g_posterFailed;

std::wstring PosterFailKey(const ThumbnailRequest& request) {
    return request.path + L"|" + std::to_wstring(request.modifiedTime) + L"|" + std::to_wstring(request.fileSize);
}

bool PosterAlreadyFailed(const ThumbnailRequest& request) {
    std::lock_guard<std::mutex> lock(g_posterFailMutex);
    return g_posterFailed.count(PosterFailKey(request)) != 0;
}

void MarkPosterFailed(const ThumbnailRequest& request) {
    std::lock_guard<std::mutex> lock(g_posterFailMutex);
    if (g_posterFailed.size() > 512) {
        g_posterFailed.clear();
    }
    g_posterFailed.insert(PosterFailKey(request));
}

ImageBuffer LoadThumbnailFromCacheOrDecode(const ThumbnailRequest& request) {
    ImageBuffer cached = LoadCachedThumbnail(
        request.path,
        request.modifiedTime,
        request.fileSize,
        request.maxWidth,
        request.maxHeight);
    if (!cached.Empty()) {
        return cached;
    }

    ImageBuffer decoded = ImageBuffer::LoadThumbnail(request.path, request.maxWidth, request.maxHeight);
    if (!decoded.Empty()) {
        (void)StoreCachedThumbnail(
            request.path,
            request.modifiedTime,
            request.fileSize,
            decoded,
            request.maxWidth,
            request.maxHeight);
    }
    return decoded;
}

// Single background worker: disk cache first, otherwise a WIC decode plus a cache write.
// Requests arrive visible-cards-first. The worker never touches GalleryWindow::Impl; results are
// posted to the gallery HWND with a generation tag and dropped when the tag is stale.
class ThumbnailWorker {
public:
    ThumbnailWorker(HWND target, uint32_t generation) noexcept
        : hwnd_(target), generation_(generation) {
        stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = std::thread([this]() { Run(); });
    }

    ~ThumbnailWorker() {
        Stop();
        if (stopEvent_ != nullptr) {
            ::CloseHandle(stopEvent_);
        }
    }

    ThumbnailWorker(const ThumbnailWorker&) = delete;
    ThumbnailWorker& operator=(const ThumbnailWorker&) = delete;

    void Request(std::vector<ThumbnailRequest> requests) {
        if (requests.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                return;
            }
            for (auto& request : requests) {
                queue_.push_back(std::move(request));
            }
        }
        cv_.notify_one();
    }

    // Stops accepting requests, drops the backlog, and joins the thread.
    void Stop() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            hwnd_ = nullptr;
            queue_.clear();
            // Do not wait for a poster helper: kill the one this worker started (handle owned
            // here), so the UI thread joins in milliseconds.
            if (helperProcess_ != nullptr) {
                ::TerminateProcess(helperProcess_, 1);
            }
        }
        cv_.notify_all();
        if (stopEvent_ != nullptr) {
            ::SetEvent(stopEvent_);  // wakes a worker waiting on its helper
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    // Posts one result to the gallery window (dropped when the worker has been stopped).
    void Deliver(const ThumbnailRequest& request, ImageBuffer buffer) {
        auto* result = new ThumbnailLoadResult();
        result->generation = generation_;
        result->request = request;
        result->buffer = std::move(buffer);
        HWND target = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            target = hwnd_;
        }
        bool posted = false;
        if (target != nullptr) {
            posted = ::PostMessageW(target, kMsgThumbnailReady, 0, reinterpret_cast<LPARAM>(result)) != FALSE;
        }
        if (!posted) {
            delete result;
        }
    }

    // Starts one helper for all `jobs` and waits for it. Returns false when the worker was
    // stopped meanwhile (the helper is then killed and its outputs are not used).
    bool RunPosterHelper(const std::vector<VideoThumbJob>& jobs, int maxWidth, int maxHeight) {
        wchar_t exePath[MAX_PATH]{};
        if (::GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
            return true;
        }
        const std::wstring args = std::wstring(kVideoThumbSwitch) + SerializeVideoThumbBatch(jobs, maxWidth, maxHeight);
        // PELLIC_POSTER_HELPER_CMD replaces the executable part (tests inject a slow fake).
        wchar_t overrideCmd[1024]{};
        const DWORD overrideLen = ::GetEnvironmentVariableW(L"PELLIC_POSTER_HELPER_CMD", overrideCmd, 1024);
        std::wstring cmd = (overrideLen > 0 && overrideLen < 1024) ? std::wstring(overrideCmd) + L" " + args
                                                                   : L"\"" + std::wstring(exePath) + L"\" " + args;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        // CreateProcessW can take a long time (image scan); it runs outside the lock so Stop() never waits on it.
        if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                              CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED, nullptr, nullptr,
                              &si, &pi)) {
            LogWarning(L"gallery", L"video poster helper could not start: " + FormatErrorCode(::GetLastError()));
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                ::TerminateProcess(pi.hProcess, 1);  // the suspended helper this worker just started
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
                return false;
            }
            if (HANDLE job = PosterHelperJob()) {
                ::AssignProcessToJobObject(job, pi.hProcess);
            }
            ::ResumeThread(pi.hThread);
            helperProcess_ = pi.hProcess;
        }
        ::CloseHandle(pi.hThread);
        const DWORD timeout = kPosterHelperTimeoutMs + static_cast<DWORD>(jobs.size() - 1) * 3000;
        // Wait for the helper or for Stop(); never for the helper to die: tearing down a killed
        // process can take over a second on a loaded machine, and the job object reaps it anyway.
        const HANDLE waitHandles[2] = {pi.hProcess, stopEvent_};
        const DWORD waited = ::WaitForMultipleObjects(stopEvent_ != nullptr ? 2 : 1, waitHandles, FALSE, timeout);
        bool stopped = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (waited != WAIT_OBJECT_0) {
                ::TerminateProcess(pi.hProcess, 1);  // the helper this worker started
            }
            helperProcess_ = nullptr;
            ::CloseHandle(pi.hProcess);
            stopped = stop_;
        }
        return !stopped;
    }

    // Poster frames for uncached MP4 requests: one helper process for the whole batch.
    void ProcessVideoBatch(const std::vector<ThumbnailRequest>& pending) {
        wchar_t tempDir[MAX_PATH]{};
        if (pending.empty() || ::GetTempPathW(MAX_PATH, tempDir) == 0) {
            for (const auto& request : pending) {
                Deliver(request, ImageBuffer());
            }
            return;
        }
        static std::atomic<uint32_t> counter{0};
        std::vector<VideoThumbJob> jobs;
        for (const auto& request : pending) {
            jobs.push_back({request.path, std::wstring(tempDir) + L"pellic_poster_" +
                                              std::to_wstring(::GetCurrentProcessId()) + L"_" +
                                              std::to_wstring(counter.fetch_add(1)) + L".jpg"});
        }
        const bool completed = RunPosterHelper(jobs, pending[0].maxWidth, pending[0].maxHeight);
        for (size_t i = 0; i < pending.size(); ++i) {
            ImageBuffer poster;
            if (completed) {
                poster = ImageBuffer::LoadThumbnail(jobs[i].outPath, pending[i].maxWidth, pending[i].maxHeight);
                if (!poster.Empty()) {
                    (void)StoreCachedThumbnail(pending[i].path, pending[i].modifiedTime, pending[i].fileSize, poster,
                                               pending[i].maxWidth, pending[i].maxHeight);
                } else {
                    MarkPosterFailed(pending[i]);
                }
            }
            ::DeleteFileW(jobs[i].outPath.c_str());  // also on failure and abort
            Deliver(pending[i], std::move(poster));
        }
    }

    void Run() noexcept {
        const HRESULT comHr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        for (;;) {
            std::vector<ThumbnailRequest> batch;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
                if (stop_) {
                    break;
                }
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
                if (IsMp4Request(batch[0])) {
                    // Other queued MP4s of the same size ride in the same helper process.
                    for (auto it = queue_.begin(); it != queue_.end() && batch.size() < kMaxPosterBatch;) {
                        if (IsMp4Request(*it) && it->maxWidth == batch[0].maxWidth && it->maxHeight == batch[0].maxHeight) {
                            batch.push_back(std::move(*it));
                            it = queue_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                busy_ = true;
            }

            std::vector<ThumbnailRequest> pendingVideos;
            for (auto& request : batch) {
                if (!IsMp4Request(request)) {
                    Deliver(request, LoadThumbnailFromCacheOrDecode(request));
                    continue;
                }
                ImageBuffer cached = LoadCachedThumbnail(
                    request.path, request.modifiedTime, request.fileSize, request.maxWidth, request.maxHeight);
                if (!cached.Empty()) {
                    Deliver(request, std::move(cached));
                } else if (PosterAlreadyFailed(request)) {
                    Deliver(request, ImageBuffer());
                } else {
                    pendingVideos.push_back(request);
                }
            }
            ProcessVideoBatch(pendingVideos);

            bool idle = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                busy_ = false;
                idle = !stop_ && queue_.empty();
            }

            // Cache maintenance runs once the visible work is drained, never while painting.
            if (idle) {
                PruneThumbnailCache();
            }
        }

        if (comHr == S_OK || comHr == S_FALSE) {
            ::CoUninitialize();
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<ThumbnailRequest> queue_;
    std::thread thread_;
    HWND hwnd_ = nullptr;
    HANDLE helperProcess_ = nullptr;  // guarded by mutex_
    HANDLE stopEvent_ = nullptr;      // set by Stop(); manual-reset
    uint32_t generation_ = 0;
    bool busy_ = false;
    bool stop_ = false;
};

}  // namespace

struct GalleryWindow::Impl {
    GalleryWindow* owner = nullptr;
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    HWND tooltipHwnd = nullptr;
    GalleryCallbacks callbacks;

    float dpiScale = 1.0f;
    int clientW = 0;
    int clientH = 0;

    std::optional<GdiplusScope> gdipScope;
    ImageBuffer backBuffer;

    UniqueHFont fontTitle;
    UniqueHFont fontPill;
    UniqueHFont fontTimestamp;
    UniqueHFont fontButton;

    std::vector<CaptureItem> items;
    std::unordered_set<std::wstring> selectedPaths;
    int anchorIndex = -1;
    std::unordered_map<std::wstring, CachedThumbnail> thumbCache;
    std::unique_ptr<ThumbnailWorker> thumbWorker;
    std::unordered_map<std::wstring, std::pair<uint64_t, uint64_t>> pendingThumbs;
    uint32_t thumbGeneration = 0;

    int scrollY = 0;

    int hoveredHeaderBtn = -1;
    int pressedHeaderBtn = -1;
    int hoveredCardIndex = -1;
    bool hoveredEmptyBtn = false;
    bool pressedEmptyBtn = false;
    bool hoveredScrollbar = false;

    int mouseDownCardIndex = -1;
    int deferSingleSelectIndex = -1;
    POINT mouseDownPt{};

    bool draggingWindow = false;
    bool userDraggedWindow = false;
    POINT dragWindowStartCursor{};
    RECT dragWindowStartRect{};

    bool draggingScrollbar = false;
    int dragScrollStartY = 0;
    int dragScrollInitialScrollY = 0;

    bool cursorInside = false;
    bool trackingMouseLeave = false;
    bool isDraggingOle = false;
    bool inContextMenu = false;
    bool autoHideRequested = false;
    bool releasing = false;

    std::wstring toastText;
    bool showToast = false;

    int Scale(int dip) const noexcept {
        return ScaleDip(dip, dpiScale);
    }

    float ScaleF(int dip) const noexcept {
        return static_cast<float>(dip) * dpiScale;
    }

    static bool RegisterGalleryClass(HINSTANCE inst) noexcept {
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (::GetClassInfoExW(inst, kGalleryWindowClass, &existing)) {
            return true;
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &Impl::StaticWndProc;
        wc.hInstance = inst;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kGalleryWindowClass;

        if (::RegisterClassExW(&wc) != 0) {
            return true;
        }
        return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    static LRESULT CALLBACK StaticWndProc(HWND window, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            auto* self = static_cast<Impl*>(cs->lpCreateParams);
            if (self) {
                self->hwnd = window;
                ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            }
            return TRUE;
        }

        auto* self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!self) {
            return ::DefWindowProcW(window, msg, wParam, lParam);
        }

        if (msg == WM_NCDESTROY) {
            ::SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            self->hwnd = nullptr;
            return ::DefWindowProcW(window, msg, wParam, lParam);
        }

        return self->HandleMessage(msg, wParam, lParam);
    }

    void RecreateFonts() noexcept {
        fontTitle = theme::CreateUiFont(dpiScale, 14, FW_SEMIBOLD);
        fontPill = theme::CreateUiFont(dpiScale, 11, FW_SEMIBOLD);
        fontTimestamp = theme::CreateUiFont(dpiScale, 11, FW_NORMAL);
        fontButton = theme::CreateUiFont(dpiScale, 12, FW_SEMIBOLD);
    }

    RECT GetHeaderButtonRect(int index) const noexcept {
        const int headerH = Scale(kHeaderHeightDip);
        const int btnW = Scale(kHeaderBtnWidthDip);
        const int btnH = Scale(kHeaderBtnHeightDip);
        const int gap = Scale(kHeaderBtnGapDip);
        const int rightPad = Scale(kHeaderPadRightDip);
        const int count = static_cast<int>(HeaderButton::Count);

        const int reverseIdx = (count - 1) - index;
        const int right = clientW - rightPad - reverseIdx * (btnW + gap);
        const int left = right - btnW;
        const int top = (headerH - btnH) / 2;
        return RECT{left, top, right, top + btnH};
    }

    int HitTestHeaderButton(int x, int y) const noexcept {
        const POINT pt{x, y};
        for (int i = 0; i < static_cast<int>(HeaderButton::Count); ++i) {
            const RECT rc = GetHeaderButtonRect(i);
            if (::PtInRect(&rc, pt)) {
                return i;
            }
        }
        return -1;
    }

    struct GridMetrics {
        int viewportTop = 0;
        int viewportHeight = 0;
        int padLeft = 0;
        int padTop = 0;
        int padBottom = 0;
        int gap = 0;
        int cardW = 0;
        int cardH = 0;
        int rowCount = 0;
        int contentHeight = 0;
        int maxScrollY = 0;
    };

    GridMetrics ComputeGridMetrics() const noexcept {
        GridMetrics m{};
        m.viewportTop = Scale(kHeaderHeightDip);
        m.viewportHeight = (std::max)(0, clientH - m.viewportTop);
        m.padLeft = Scale(kGridPadLeftDip);
        const int padRight = Scale(kGridPadRightDip);
        m.padTop = Scale(kGridPadTopDip);
        m.padBottom = Scale(kGridPadBottomDip);
        m.gap = Scale(kGridGapDip);

        const int availW = (std::max)(0, clientW - m.padLeft - padRight);
        m.cardW = (std::max)(40, (availW - m.gap * (kCardColumns - 1)) / kCardColumns);
        m.cardH = Scale(kCardTotalHeightDip);

        m.rowCount = static_cast<int>((items.size() + static_cast<size_t>(kCardColumns) - 1) / static_cast<size_t>(kCardColumns));
        if (m.rowCount > 0) {
            m.contentHeight = m.padTop + m.padBottom + m.rowCount * m.cardH + (m.rowCount - 1) * m.gap;
        } else {
            m.contentHeight = 0;
        }
        m.maxScrollY = (std::max)(0, m.contentHeight - m.viewportHeight);
        return m;
    }

    RECT GetCardRect(size_t index, const GridMetrics& m) const noexcept {
        const int row = static_cast<int>(index / static_cast<size_t>(kCardColumns));
        const int col = static_cast<int>(index % static_cast<size_t>(kCardColumns));
        const int x = m.padLeft + col * (m.cardW + m.gap);
        const int y = m.viewportTop + m.padTop + row * (m.cardH + m.gap) - scrollY;
        return RECT{x, y, x + m.cardW, y + m.cardH};
    }

    int HitTestCard(int x, int y) const noexcept {
        const GridMetrics m = ComputeGridMetrics();
        if (y < m.viewportTop || y >= clientH) {
            return -1;
        }
        const POINT pt{x, y};
        for (size_t i = 0; i < items.size(); ++i) {
            const RECT rc = GetCardRect(i, m);
            if (rc.bottom <= m.viewportTop || rc.top >= clientH) {
                continue;
            }
            if (::PtInRect(&rc, pt)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    RECT GetEmptyCaptureButtonRect() const noexcept {
        const int headerH = Scale(kHeaderHeightDip);
        const int btnW = Scale(132);
        const int btnH = Scale(34);
        const int cx = clientW / 2;
        const int cy = headerH + (clientH - headerH) / 2 + Scale(24);
        return RECT{cx - btnW / 2, cy - btnH / 2, cx + btnW / 2, cy + btnH / 2};
    }

    bool GetScrollbarRects(RECT& outTrack, RECT& outThumb, const GridMetrics& m) const noexcept {
        if (m.maxScrollY <= 0 || m.viewportHeight <= 0 || m.contentHeight <= 0) {
            outTrack = RECT{};
            outThumb = RECT{};
            return false;
        }

        const int barW = (hoveredScrollbar || draggingScrollbar)
            ? Scale(kScrollbarHoverWidthDip)
            : Scale(kScrollbarWidthDip);
        const int rightMargin = Scale(kScrollbarRightMarginDip);
        const int vertPad = Scale(kScrollbarVertPadDip);

        const int trackTop = m.viewportTop + vertPad;
        const int trackBottom = (std::max)(trackTop + 1, clientH - vertPad);
        const int trackH = trackBottom - trackTop;

        outTrack = RECT{clientW - rightMargin - barW, trackTop, clientW - rightMargin, trackBottom};

        const int minThumb = (std::min)(trackH, Scale(kScrollbarMinThumbDip));
        int thumbH = static_cast<int>(
            (static_cast<double>(m.viewportHeight) / static_cast<double>(m.contentHeight)) *
            static_cast<double>(trackH));
        thumbH = std::clamp(thumbH, minThumb, trackH);

        const int movable = (std::max)(0, trackH - thumbH);
        const int thumbOffset = (m.maxScrollY > 0 && movable > 0)
            ? static_cast<int>((static_cast<double>(scrollY) / static_cast<double>(m.maxScrollY)) * static_cast<double>(movable) + 0.5)
            : 0;
        const int thumbTop = trackTop + std::clamp(thumbOffset, 0, movable);
        outThumb = RECT{outTrack.left, thumbTop, outTrack.right, thumbTop + thumbH};
        return true;
    }

    bool HitTestScrollbar(int x, int y, bool* outOnThumb = nullptr) const noexcept {
        const GridMetrics m = ComputeGridMetrics();
        RECT track{};
        RECT thumb{};
        if (!GetScrollbarRects(track, thumb, m)) {
            return false;
        }
        RECT hitTrack = track;
        hitTrack.left -= Scale(6);
        const POINT pt{x, y};
        if (!::PtInRect(&hitTrack, pt)) {
            return false;
        }
        if (outOnThumb) {
            RECT hitThumb = thumb;
            hitThumb.left -= Scale(6);
            *outOnThumb = (::PtInRect(&hitThumb, pt) != FALSE);
        }
        return true;
    }

    void ClampScrollY() noexcept {
        const GridMetrics m = ComputeGridMetrics();
        scrollY = std::clamp(scrollY, 0, m.maxScrollY);
    }

    void EnsureIndexVisible(int index) noexcept {
        if (index < 0 || static_cast<size_t>(index) >= items.size()) {
            return;
        }
        const GridMetrics m = ComputeGridMetrics();
        const int row = index / kCardColumns;
        const int itemTopInContent = m.padTop + row * (m.cardH + m.gap);
        const int itemBottomInContent = itemTopInContent + m.cardH + m.padBottom;

        if (itemTopInContent - m.padTop < scrollY) {
            scrollY = (std::max)(0, itemTopInContent - m.padTop);
        } else if (itemBottomInContent > scrollY + m.viewportHeight) {
            scrollY = (std::max)(0, itemBottomInContent - m.viewportHeight);
        }
        ClampScrollY();
    }

    bool IsSelected(const std::wstring& path) const {
        return selectedPaths.find(path) != selectedPaths.end();
    }

    std::vector<std::wstring> GatherSelectedPathsInOrder() const {
        std::vector<std::wstring> result;
        if (selectedPaths.empty()) {
            return result;
        }
        result.reserve(selectedPaths.size());
        for (const auto& item : items) {
            if (selectedPaths.find(item.path) != selectedPaths.end()) {
                result.push_back(item.path);
            }
        }
        return result;
    }

    std::wstring PrimarySelectedPath() const {
        for (const auto& item : items) {
            if (selectedPaths.find(item.path) != selectedPaths.end()) {
                return item.path;
            }
        }
        return {};
    }

    // Fills the back buffer before the window is shown so the first visible frame is complete.
    void RenderFirstFrame() {
        if (!hwnd || clientW <= 0 || clientH <= 0) {
            return;
        }
        UniqueHDC referenceDC(::CreateCompatibleDC(nullptr));
        if (!referenceDC) {
            return;
        }
        RenderToBackBuffer(referenceDC.get());
    }

    void Invalidate() const noexcept {
        if (hwnd) {
            ::InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void PauseAutoHideTimer() noexcept {
        if (hwnd) {
            ::KillTimer(hwnd, kTimerAutoHide);
        }
    }

    void MaybeStartAutoHideTimer(UINT delayMs) noexcept {
        if (!hwnd || !owner || owner->IsPinned() || owner->autoHideMs_ == 0 || delayMs == 0) {
            return;
        }
        if (cursorInside || isDraggingOle || inContextMenu || draggingWindow || draggingScrollbar) {
            return;
        }
        ::SetTimer(hwnd, kTimerAutoHide, delayMs, nullptr);
    }

    void DockToPrimaryBottomRight() noexcept {
        if (!hwnd || !::IsWindow(hwnd)) {
            return;
        }
        HMONITOR monitor = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!::GetMonitorInfoW(monitor, &mi)) {
            mi.rcWork = RECT{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
        }

        const int widthPx = ScaleDip(kWindowWidthDip, dpiScale);
        const int heightPx = ScaleDip(kWindowHeightDip, dpiScale);
        const int marginPx = ScaleDip(kWorkAreaMarginDip, dpiScale);

        const int workW = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
        const int workH = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
        const int finalW = (std::min)(widthPx, (std::max)(200, workW));
        const int finalH = (std::min)(heightPx, (std::max)(200, workH));

        const int finalX = (std::max)(
            static_cast<int>(mi.rcWork.left),
            static_cast<int>(mi.rcWork.right) - finalW - marginPx);
        const int finalY = (std::max)(
            static_cast<int>(mi.rcWork.top),
            static_cast<int>(mi.rcWork.bottom) - finalH - marginPx);

        ::SetWindowPos(
            hwnd,
            HWND_TOPMOST,
            finalX,
            finalY,
            finalW,
            finalH,
            SWP_NOACTIVATE);
    }

    void UpdateCursorInsideState() noexcept {
        if (!hwnd) {
            return;
        }
        POINT pt{};
        RECT wr{};
        if (::GetCursorPos(&pt) && ::GetWindowRect(hwnd, &wr)) {
            cursorInside = (::PtInRect(&wr, pt) != FALSE);
        } else {
            cursorInside = false;
        }
    }

    void ArmMouseLeaveTracking() noexcept {
        if (!hwnd || trackingMouseLeave) {
            return;
        }
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        if (::TrackMouseEvent(&tme)) {
            trackingMouseLeave = true;
        }
    }

    void InitTooltips() noexcept {
        if (!hwnd || tooltipHwnd) {
            return;
        }
        INITCOMMONCONTROLSEX icc{};
        icc.dwSize = sizeof(icc);
        icc.dwICC = ICC_WIN95_CLASSES;
        ::InitCommonControlsEx(&icc);

        tooltipHwnd = ::CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TRANSPARENT,
            TOOLTIPS_CLASSW,
            nullptr,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            hwnd,
            nullptr,
            hInst,
            nullptr);
        if (!tooltipHwnd) {
            return;
        }

        ::SetWindowTheme(tooltipHwnd, L"DarkMode_Explorer", nullptr);
        EnableDarkRoundedWindow(tooltipHwnd, true);
        ::SendMessageW(tooltipHwnd, TTM_SETMAXTIPWIDTH, 0, 240);

        for (int i = 0; i < static_cast<int>(HeaderButton::Count); ++i) {
            TTTOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_SUBCLASS;
            ti.hwnd = hwnd;
            ti.uId = static_cast<UINT_PTR>(i);
            ti.rect = GetHeaderButtonRect(i);
            ti.lpszText = const_cast<wchar_t*>(GetTooltipText(i));
            ::SendMessageW(tooltipHwnd, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        }
    }

    const wchar_t* GetTooltipText(int btnIndex) const noexcept {
        switch (static_cast<HeaderButton>(btnIndex)) {
            case HeaderButton::Capture:
                return UiText(UiTextId::GalleryNewCapture);
            case HeaderButton::OpenFolder:
                return UiText(UiTextId::GalleryOpenFolder);
            case HeaderButton::Settings:
                return UiText(UiTextId::GallerySettings);
            case HeaderButton::Pin:
                return UiText((owner && owner->IsPinned()) ? UiTextId::GalleryUnpin : UiTextId::GalleryPin);
            case HeaderButton::Close:
                return UiText(UiTextId::GalleryClose);
            default:
                return L"";
        }
    }

    void UpdateTooltipRectsAndText() noexcept {
        if (!tooltipHwnd || !hwnd) {
            return;
        }
        for (int i = 0; i < static_cast<int>(HeaderButton::Count); ++i) {
            TTTOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.hwnd = hwnd;
            ti.uId = static_cast<UINT_PTR>(i);
            ti.rect = GetHeaderButtonRect(i);
            ti.lpszText = const_cast<wchar_t*>(GetTooltipText(i));
            ::SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
            ::SendMessageW(tooltipHwnd, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
        }
    }

    // The interface language changed: the tooltip control keeps its own copy of each label, so the
    // texts are re-sent, a tip still showing the old wording is popped, the transient toast is
    // dropped and the window repaints. Cards, thumbnails and the selection are untouched.
    void ApplyLanguage() noexcept {
        UpdateTooltipRectsAndText();
        if (tooltipHwnd && ::IsWindow(tooltipHwnd)) {
            ::SendMessageW(tooltipHwnd, TTM_POP, 0, 0);
        }
        if (showToast) {
            showToast = false;
            toastText.clear();
        }
        Invalidate();
    }

    void HandleHeaderLButtonDown(int x, int y) noexcept {
        const int btn = HitTestHeaderButton(x, y);
        if (btn >= 0) {
            pressedHeaderBtn = btn;
            ::SetCapture(hwnd);
            Invalidate();
            return;
        }

        // Dragging empty header space moves the window smoothly.
        if (::GetCursorPos(&dragWindowStartCursor) && ::GetWindowRect(hwnd, &dragWindowStartRect)) {
            draggingWindow = true;
            ::SetCapture(hwnd);
        }
    }

    void ShowToastMessage(const std::wstring& msg) {
        toastText = msg;
        showToast = !toastText.empty();
        if (hwnd && showToast) {
            ::SetTimer(hwnd, kTimerToast, kToastDurationMs, nullptr);
        }
        Invalidate();
    }

    void PruneAndRefreshItems(const std::wstring& highlightPath, bool scrollToBottomIfNoHighlight = false) {
        items = ListCaptures();
        std::sort(items.begin(), items.end(), [](const CaptureItem& a, const CaptureItem& b) {
            if (a.modifiedTime != b.modifiedTime) {
                return a.modifiedTime < b.modifiedTime;
            }
            return ::_wcsicmp(a.fileName.c_str(), b.fileName.c_str()) < 0;
        });

        std::unordered_map<std::wstring, const CaptureItem*> byPath;
        byPath.reserve(items.size());
        for (const auto& item : items) {
            byPath.emplace(item.path, &item);
        }

        // Remove stale or modified thumbnails from cache.
        for (auto it = thumbCache.begin(); it != thumbCache.end();) {
            const auto found = byPath.find(it->first);
            if (found == byPath.end() ||
                found->second->modifiedTime != it->second.modifiedTime ||
                found->second->fileSize != it->second.fileSize ||
                (!highlightPath.empty() && PathsEqualInsensitive(it->first, highlightPath))) {
                it = thumbCache.erase(it);
            } else {
                ++it;
            }
        }

        // Drop queued requests for captures that vanished or changed on disk.
        for (auto it = pendingThumbs.begin(); it != pendingThumbs.end();) {
            const auto found = byPath.find(it->first);
            if (found == byPath.end() ||
                found->second->modifiedTime != it->second.first ||
                found->second->fileSize != it->second.second) {
                it = pendingThumbs.erase(it);
            } else {
                ++it;
            }
        }

        if (!highlightPath.empty()) {
            selectedPaths.clear();
            anchorIndex = -1;
            for (size_t i = 0; i < items.size(); ++i) {
                if (PathsEqualInsensitive(items[i].path, highlightPath)) {
                    selectedPaths.insert(items[i].path);
                    anchorIndex = static_cast<int>(i);
                    EnsureIndexVisible(anchorIndex);
                    break;
                }
            }
        } else {
            for (auto it = selectedPaths.begin(); it != selectedPaths.end();) {
                if (byPath.find(*it) == byPath.end()) {
                    it = selectedPaths.erase(it);
                } else {
                    ++it;
                }
            }
            if (items.empty()) {
                anchorIndex = -1;
            } else if (anchorIndex >= static_cast<int>(items.size())) {
                anchorIndex = static_cast<int>(items.size()) - 1;
            }
            if (scrollToBottomIfNoHighlight) {
                const GridMetrics m = ComputeGridMetrics();
                scrollY = m.maxScrollY;
            }
        }

        ClampScrollY();
        Invalidate();
    }

    void EnsureWorkerStarted() {
        if (thumbWorker || !hwnd) {
            return;
        }
        thumbGeneration = ++g_thumbnailGenerationCounter;
        thumbWorker = std::make_unique<ThumbnailWorker>(hwnd, thumbGeneration);
    }

    void DrainThumbnailMessages() noexcept {
        if (!hwnd) {
            return;
        }
        MSG msg{};
        while (::PeekMessageW(&msg, hwnd, kMsgThumbnailReady, kMsgThumbnailReady, PM_REMOVE)) {
            delete reinterpret_cast<ThumbnailLoadResult*>(msg.lParam);
        }
    }

    void StopWorker() noexcept {
        if (thumbWorker) {
            thumbWorker->Stop();
            thumbWorker.reset();
        }
        pendingThumbs.clear();
        DrainThumbnailMessages();
    }

    int FindItemIndex(const std::wstring& path) const noexcept {
        for (size_t i = 0; i < items.size(); ++i) {
            if (PathsEqualInsensitive(items[i].path, path)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool HasThumbnail(const std::wstring& path, const CaptureItem& item, int thumbMaxW, int thumbMaxH) const {
        const auto it = thumbCache.find(path);
        return it != thumbCache.end() &&
               it->second.modifiedTime == item.modifiedTime &&
               it->second.fileSize == item.fileSize &&
               it->second.maxWidth == thumbMaxW &&
               it->second.maxHeight == thumbMaxH;
    }

    // Queues missing thumbnails for the visible cards, then the prefetch buffer, and returns
    // immediately: painting never decodes.
    void RequestThumbnailsForRange(int firstVis, int lastVis, int thumbMaxW, int thumbMaxH) {
        if (items.empty() || thumbMaxW <= 0 || thumbMaxH <= 0 || !thumbWorker) {
            return;
        }

        const int total = static_cast<int>(items.size());
        const int prefFirst = (std::max)(0, firstVis - 2);
        const int prefLast = (std::min)(total - 1, lastVis + kThumbPrefetchBufferCards);

        std::vector<ThumbnailRequest> requests;
        requests.reserve(static_cast<size_t>(prefLast - prefFirst + 1));

        for (int pass = 0; pass < 2; ++pass) {
            const int from = (pass == 0) ? firstVis : prefFirst;
            const int to = (pass == 0) ? lastVis : prefLast;
            for (int i = from; i <= to; ++i) {
                if (i < 0 || i >= total) {
                    continue;
                }
                const CaptureItem& item = items[static_cast<size_t>(i)];
                if (HasThumbnail(item.path, item, thumbMaxW, thumbMaxH)) {
                    continue;
                }

                const auto pendingIt = pendingThumbs.find(item.path);
                if (pendingIt != pendingThumbs.end()) {
                    if (pendingIt->second.first == item.modifiedTime &&
                        pendingIt->second.second == item.fileSize) {
                        continue;
                    }
                    pendingThumbs.erase(pendingIt);
                }

                pendingThumbs.emplace(item.path, std::make_pair(item.modifiedTime, item.fileSize));

                ThumbnailRequest request;
                request.path = item.path;
                request.modifiedTime = item.modifiedTime;
                request.fileSize = item.fileSize;
                request.isVideo = item.isVideo;
                request.maxWidth = thumbMaxW;
                request.maxHeight = thumbMaxH;
                requests.push_back(std::move(request));
            }
        }

        if (!requests.empty()) {
            thumbWorker->Request(std::move(requests));
        }
    }

    void InvalidateCard(int index) noexcept {
        if (!hwnd || !::IsWindow(hwnd) || index < 0 || index >= static_cast<int>(items.size())) {
            return;
        }
        const GridMetrics m = ComputeGridMetrics();
        RECT rc = GetCardRect(static_cast<size_t>(index), m);
        rc.top = (std::max)(rc.top, static_cast<LONG>(m.viewportTop));
        rc.bottom = (std::min)(rc.bottom, static_cast<LONG>(clientH));
        if (rc.bottom <= rc.top || rc.right <= rc.left) {
            return;
        }
        ::InvalidateRect(hwnd, &rc, FALSE);
    }

    void ApplyThumbnailResult(ThumbnailLoadResult& result) {
        pendingThumbs.erase(result.request.path);

        const int index = FindItemIndex(result.request.path);
        if (index < 0) {
            return;
        }
        const CaptureItem& item = items[static_cast<size_t>(index)];
        if (item.modifiedTime != result.request.modifiedTime ||
            item.fileSize != result.request.fileSize) {
            return;
        }

        CachedThumbnail entry;
        entry.modifiedTime = item.modifiedTime;
        entry.fileSize = item.fileSize;
        entry.maxWidth = result.request.maxWidth;
        entry.maxHeight = result.request.maxHeight;
        entry.buffer = std::move(result.buffer);
        entry.failed = entry.buffer.Empty();
        thumbCache[item.path] = std::move(entry);

        if (thumbCache.size() > kMaxCachedThumbnails) {
            const GridMetrics m = ComputeGridMetrics();
            const int rowHeight = m.cardH + (std::max)(1, m.gap);
            const int firstRow = (std::max)(0, (scrollY + m.padTop) / rowHeight);
            const int mid = std::clamp(
                firstRow * kCardColumns + 1,
                0,
                (std::max)(0, static_cast<int>(items.size()) - 1));
            EvictFarthestThumbnails(mid);
        }

        InvalidateCard(index);
    }

    void EraseThumbCacheEntry(const std::wstring& path) {
        for (auto it = thumbCache.begin(); it != thumbCache.end(); ++it) {
            if (PathsEqualInsensitive(it->first, path)) {
                thumbCache.erase(it);
                return;
            }
        }
    }

    void EvictFarthestThumbnails(int viewportMidIndex) {
        std::unordered_map<std::wstring, int> indexMap;
        indexMap.reserve(items.size());
        for (size_t i = 0; i < items.size(); ++i) {
            indexMap.emplace(items[i].path, static_cast<int>(i));
        }

        while (thumbCache.size() > kMaxCachedThumbnails) {
            auto worstIt = thumbCache.end();
            int worstDistance = -1;
            for (auto it = thumbCache.begin(); it != thumbCache.end(); ++it) {
                const auto idxIt = indexMap.find(it->first);
                const int dist = (idxIt == indexMap.end())
                    ? 0x3FFFFFFF
                    : std::abs(idxIt->second - viewportMidIndex);
                if (dist > worstDistance) {
                    worstDistance = dist;
                    worstIt = it;
                }
            }
            if (worstIt == thumbCache.end()) {
                break;
            }
            thumbCache.erase(worstIt);
        }
    }

    // Puts the files on the clipboard as a CF_HDROP file list (videos are copied as files).
    bool CopyFilesToClipboard(const std::vector<std::wstring>& paths) {
        if (paths.empty()) {
            return false;
        }
        size_t chars = 1;
        for (const auto& path : paths) {
            chars += path.size() + 1;
        }
        const size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
        HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!mem) {
            return false;
        }
        auto* drop = static_cast<DROPFILES*>(::GlobalLock(mem));
        if (!drop) {
            ::GlobalFree(mem);
            return false;
        }
        drop->pFiles = sizeof(DROPFILES);
        drop->fWide = TRUE;
        auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(drop) + sizeof(DROPFILES));
        for (const auto& path : paths) {
            std::memcpy(dst, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
            dst += path.size() + 1;
        }
        ::GlobalUnlock(mem);
        bool ok = false;
        if (::OpenClipboard(hwnd)) {
            ::EmptyClipboard();
            ok = ::SetClipboardData(CF_HDROP, mem) != nullptr;
            ::CloseClipboard();
        }
        if (!ok) {
            ::GlobalFree(mem);
        }
        return ok;
    }

    // Images open in the editor; videos and GIFs open in the default player.
    void OpenItem(const std::wstring& path) {
        if (path.empty()) {
            return;
        }
        if (IsVideoPath(path)) {
            ::ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        auto cb = callbacks.onOpenEditor;
        if (cb) {
            cb(path);
        }
    }

    void CopyPrimaryImageToClipboard() {
        const std::wstring primary = PrimarySelectedPath();
        if (primary.empty()) {
            return;
        }
        if (IsVideoPath(primary)) {
            if (CopyFilesToClipboard(GatherSelectedPathsInOrder())) {
                ShowToastMessage(UiText(UiTextId::Copied));
            }
            return;
        }
        ImageBuffer full = ImageBuffer::LoadFromFile(primary);
        if (full.Empty()) {
            return;
        }
        const bool ok = full.CopyToClipboard(hwnd);
        full.Reset();
        if (ok) {
            ShowToastMessage(UiText(UiTextId::Copied));
        }
    }

    void DeleteSelectedItems() {
        const std::vector<std::wstring> paths = GatherSelectedPathsInOrder();
        if (paths.empty()) {
            return;
        }
        if (MoveFilesToRecycleBin(paths)) {
            for (const auto& path : paths) {
                RemoveCachedThumbnailsForSource(path);
                EraseThumbCacheEntry(path);
            }
            PruneAndRefreshItems(L"");
        }
    }

    void InvokeHeaderButtonAction(HeaderButton btn) {
        switch (btn) {
            case HeaderButton::Capture: {
                auto cb = callbacks.onRequestCapture;
                if (cb) {
                    cb();
                }
                break;
            }
            case HeaderButton::OpenFolder:
                OpenFolderInExplorer(GetPicturesPellicDir());
                break;
            case HeaderButton::Settings: {
                auto cb = callbacks.onOpenSettings;
                if (cb) {
                    cb();
                }
                break;
            }
            case HeaderButton::Pin:
                if (owner) {
                    owner->SetPinned(!owner->IsPinned());
                }
                break;
            case HeaderButton::Close:
                if (owner) {
                    owner->HideAndRelease();
                }
                break;
            default:
                break;
        }
    }

    void DrawHeaderIcons(Gdiplus::Graphics& g, int btnIdx, const RECT& rc, bool hovered, bool pressed) const {
        const auto btn = static_cast<HeaderButton>(btnIdx);
        const bool isPinnedBtn = (btn == HeaderButton::Pin) && owner && owner->IsPinned();

        if (pressed || hovered || isPinnedBtn) {
            Gdiplus::Color fillColor = theme::ToGdiplusColor(theme::kBgSurfaceHover);
            if (pressed) {
                fillColor = theme::ToGdiplusColor(theme::kBgSurfaceActive);
            } else if (btn == HeaderButton::Close && hovered) {
                fillColor = Gdiplus::Color(200, 239, 68, 68);
            } else if (isPinnedBtn) {
                fillColor = hovered
                    ? Gdiplus::Color(70, 59, 130, 246)
                    : Gdiplus::Color(46, 59, 130, 246);
            }

            Gdiplus::GraphicsPath pillPath;
            theme::AddRoundedRect(
                pillPath,
                static_cast<float>(rc.left),
                static_cast<float>(rc.top),
                static_cast<float>(rc.right - rc.left),
                static_cast<float>(rc.bottom - rc.top),
                ScaleF(theme::kRadiusSmall));
            Gdiplus::SolidBrush fillBrush(fillColor);
            g.FillPath(&fillBrush, &pillPath);
        }

        Gdiplus::Color strokeColor = theme::ToGdiplusColor(theme::kTextSecondary);
        if (isPinnedBtn) {
            strokeColor = theme::ToGdiplusColor(theme::kAccentHover);
        } else if (hovered || pressed) {
            strokeColor = theme::ToGdiplusColor(theme::kTextPrimary);
        }

        const float cx = static_cast<float>(rc.left + rc.right) * 0.5f;
        const float cy = static_cast<float>(rc.top + rc.bottom) * 0.5f;
        const float s = dpiScale;

        Gdiplus::Pen pen(strokeColor, 1.5f * s);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        pen.SetLineJoin(Gdiplus::LineJoinRound);

        switch (btn) {
            case HeaderButton::Capture: {
                // Viewfinder corners + center plus
                const float r = 6.0f * s;
                const float arm = 3.2f * s;
                // Top-left
                g.DrawLine(&pen, cx - r, cy - r + arm, cx - r, cy - r);
                g.DrawLine(&pen, cx - r, cy - r, cx - r + arm, cy - r);
                // Top-right
                g.DrawLine(&pen, cx + r - arm, cy - r, cx + r, cy - r);
                g.DrawLine(&pen, cx + r, cy - r, cx + r, cy - r + arm);
                // Bottom-right
                g.DrawLine(&pen, cx + r, cy + r - arm, cx + r, cy + r);
                g.DrawLine(&pen, cx + r, cy + r, cx + r - arm, cy + r);
                // Bottom-left
                g.DrawLine(&pen, cx - r + arm, cy + r, cx - r, cy + r);
                g.DrawLine(&pen, cx - r, cy + r, cx - r, cy + r - arm);
                // Center plus
                const float p = 2.6f * s;
                g.DrawLine(&pen, cx - p, cy, cx + p, cy);
                g.DrawLine(&pen, cx, cy - p, cx, cy + p);
                break;
            }
            case HeaderButton::OpenFolder: {
                const float w = 13.0f * s;
                const float h = 10.0f * s;
                const float left = cx - w * 0.5f;
                const float top = cy - h * 0.5f;
                Gdiplus::GraphicsPath folder;
                folder.StartFigure();
                folder.AddLine(left, top + 2.0f * s, left, top + h);
                folder.AddLine(left, top + h, left + w, top + h);
                folder.AddLine(left + w, top + h, left + w, top + 2.5f * s);
                folder.AddLine(left + w, top + 2.5f * s, left + 5.8f * s, top + 2.5f * s);
                folder.AddLine(left + 5.8f * s, top + 2.5f * s, left + 4.3f * s, top + 0.5f * s);
                folder.AddLine(left + 4.3f * s, top + 0.5f * s, left + 0.8f * s, top + 0.5f * s);
                folder.CloseFigure();
                g.DrawPath(&pen, &folder);
                break;
            }
            case HeaderButton::Settings: {
                const float rMid = 4.2f * s;
                const float rTip = 6.0f * s;
                const float rHole = 1.7f * s;
                g.DrawEllipse(&pen, cx - rMid, cy - rMid, rMid * 2.0f, rMid * 2.0f);
                g.DrawEllipse(&pen, cx - rHole, cy - rHole, rHole * 2.0f, rHole * 2.0f);
                constexpr float kPiOver4 = 0.7853981633974483f;
                for (int t = 0; t < 8; ++t) {
                    const float angle = static_cast<float>(t) * kPiOver4;
                    const float ca = std::cos(angle);
                    const float sa = std::sin(angle);
                    g.DrawLine(
                        &pen,
                        cx + ca * rMid,
                        cy + sa * rMid,
                        cx + ca * rTip,
                        cy + sa * rTip);
                }
                break;
            }
            case HeaderButton::Pin: {
                // Tilted pushpin
                Gdiplus::GraphicsState state = g.Save();
                g.TranslateTransform(cx, cy);
                g.RotateTransform(isPinnedBtn ? 0.0f : 35.0f);

                // Pin head bar
                g.DrawLine(&pen, -3.2f * s, -5.2f * s, 3.2f * s, -5.2f * s);
                // Body sides
                g.DrawLine(&pen, -2.1f * s, -5.2f * s, -2.5f * s, 0.4f * s);
                g.DrawLine(&pen, 2.1f * s, -5.2f * s, 2.5f * s, 0.4f * s);
                // Flange
                g.DrawLine(&pen, -4.2f * s, 0.4f * s, 4.2f * s, 0.4f * s);
                // Needle
                g.DrawLine(&pen, 0.0f, 0.4f * s, 0.0f, 6.2f * s);

                g.Restore(state);
                break;
            }
            case HeaderButton::Close: {
                const float r = 4.4f * s;
                g.DrawLine(&pen, cx - r, cy - r, cx + r, cy + r);
                g.DrawLine(&pen, cx + r, cy - r, cx - r, cy + r);
                break;
            }
            default:
                break;
        }
    }

    void DrawEmptyState(Gdiplus::Graphics& g, HDC memDC) const {
        const int headerH = Scale(kHeaderHeightDip);
        const float cx = static_cast<float>(clientW) * 0.5f;
        const float cy = static_cast<float>(headerH + (clientH - headerH) / 2) - ScaleF(26);
        const float s = dpiScale;

        // Clean centered viewfinder/image icon
        Gdiplus::Pen iconPen(theme::ToGdiplusColor(theme::kTextSecondary, 180), 1.8f * s);
        iconPen.SetLineJoin(Gdiplus::LineJoinRound);
        iconPen.SetStartCap(Gdiplus::LineCapRound);
        iconPen.SetEndCap(Gdiplus::LineCapRound);

        const float boxW = 42.0f * s;
        const float boxH = 32.0f * s;
        Gdiplus::GraphicsPath frame;
        theme::AddRoundedRect(frame, cx - boxW * 0.5f, cy - boxH * 0.5f, boxW, boxH, 6.0f * s);
        g.DrawPath(&iconPen, &frame);

        Gdiplus::PointF mountain[4] = {
            {cx - 14.0f * s, cy + 9.0f * s},
            {cx - 4.0f * s, cy - 2.0f * s},
            {cx + 4.0f * s, cy + 5.0f * s},
            {cx + 14.0f * s, cy + 9.0f * s},
        };
        g.DrawLines(&iconPen, mountain, 4);
        g.DrawEllipse(&iconPen, cx + 6.0f * s, cy - 9.0f * s, 5.0f * s, 5.0f * s);

        // Single compact capture button
        const RECT btnRc = GetEmptyCaptureButtonRect();
        Gdiplus::GraphicsPath btnPath;
        theme::AddRoundedRect(btnPath, theme::ToGdiplusRectF(btnRc), ScaleF(theme::kRadiusSmall));

        Gdiplus::Color btnBg = theme::ToGdiplusColor(theme::kAccent);
        if (pressedEmptyBtn) {
            btnBg = theme::ToGdiplusColor(theme::RgbHex(0x25, 0x63, 0xEB));
        } else if (hoveredEmptyBtn) {
            btnBg = theme::ToGdiplusColor(theme::kAccentHover);
        }
        Gdiplus::SolidBrush btnBrush(btnBg);
        g.FillPath(&btnBrush, &btnPath);

        Gdiplus::Font btnFont(memDC, fontButton.get());
        Gdiplus::SolidBrush textBrush(theme::ToGdiplusColor(theme::kTextPrimary));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(UiText(UiTextId::GalleryNewCapture), -1, &btnFont, theme::ToGdiplusRectF(btnRc), &sf, &textBrush);
    }

    void RenderToBackBuffer(HDC referenceDC) {
        if (clientW <= 0 || clientH <= 0 || !gdipScope || !gdipScope->IsActive()) {
            return;
        }
        if (backBuffer.Empty() || backBuffer.Width() != clientW || backBuffer.Height() != clientH) {
            backBuffer = ImageBuffer::Create(clientW, clientH);
            if (backBuffer.Empty()) {
                return;
            }
        }

        UniqueHDC memDC(::CreateCompatibleDC(referenceDC));
        if (!memDC) {
            return;
        }
        HGDIOBJ oldBmp = ::SelectObject(memDC.get(), backBuffer.Bitmap());

        {
            Gdiplus::Bitmap canvasBmp(
                clientW,
                clientH,
                backBuffer.Stride(),
                PixelFormat32bppARGB,
                backBuffer.Pixels());
            Gdiplus::Graphics g(&canvasBmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            g.Clear(theme::ToGdiplusColor(theme::kBgWindow));

            const GridMetrics m = ComputeGridMetrics();

            // 1. Content viewport (clipped below header)
            {
                Gdiplus::GraphicsState vpState = g.Save();
                g.SetClip(Gdiplus::Rect(0, m.viewportTop, clientW, m.viewportHeight));

                if (items.empty()) {
                    DrawEmptyState(g, memDC.get());
                } else {
                    const int wellInset = Scale(kCardWellInsetDip);
                    const int wellH = Scale(kCardWellHeightDip);
                    const int wellW = (std::max)(16, m.cardW - wellInset * 2);
                    const int thumbMaxW = (std::max)(16, wellW - Scale(4));
                    const int thumbMaxH = (std::max)(16, wellH - Scale(4));

                    // Compute visible index range
                    int firstVis = static_cast<int>(items.size());
                    int lastVis = -1;
                    for (size_t i = 0; i < items.size(); ++i) {
                        const RECT cardRc = GetCardRect(i, m);
                        if (cardRc.bottom > m.viewportTop && cardRc.top < clientH) {
                            firstVis = (std::min)(firstVis, static_cast<int>(i));
                            lastVis = (std::max)(lastVis, static_cast<int>(i));
                        }
                    }
                    if (firstVis <= lastVis) {
                        RequestThumbnailsForRange(firstVis, lastVis, thumbMaxW, thumbMaxH);
                    }

                    Gdiplus::Font tsFont(memDC.get(), fontTimestamp.get());
                    Gdiplus::StringFormat tsFmt;
                    tsFmt.SetAlignment(Gdiplus::StringAlignmentNear);
                    tsFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                    tsFmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                    tsFmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

                    const float cardRadius = ScaleF(kCardRadiusDip);
                    const float wellRadius = ScaleF(theme::kRadiusSmall);
                    const Gdiplus::Color wellBgColor(255, 16, 18, 22);
                    Gdiplus::SolidBrush wellBrush(wellBgColor);

                    for (int i = firstVis; i <= lastVis; ++i) {
                        const auto idx = static_cast<size_t>(i);
                        const auto& item = items[idx];
                        const RECT cardRc = GetCardRect(idx, m);
                        const Gdiplus::RectF cardRf = theme::ToGdiplusRectF(cardRc);

                        const bool selected = IsSelected(item.path);
                        const bool hovered = (hoveredCardIndex == i);

                        Gdiplus::Color cardBg = theme::ToGdiplusColor(theme::kBgSurface);
                        if (selected) {
                            cardBg = theme::ToGdiplusColor(theme::kBgSurfaceActive);
                        } else if (hovered) {
                            cardBg = theme::ToGdiplusColor(theme::kBgSurfaceHover);
                        }

                        Gdiplus::GraphicsPath cardPath;
                        theme::AddRoundedRect(cardPath, cardRf, cardRadius);
                        Gdiplus::SolidBrush cardBrush(cardBg);
                        g.FillPath(&cardBrush, &cardPath);

                        // Thumbnail well
                        const Gdiplus::RectF wellRf(
                            cardRf.X + static_cast<float>(wellInset),
                            cardRf.Y + static_cast<float>(wellInset),
                            static_cast<float>(wellW),
                            static_cast<float>(wellH));
                        Gdiplus::GraphicsPath wellPath;
                        theme::AddRoundedRect(wellPath, wellRf, wellRadius);
                        g.FillPath(&wellBrush, &wellPath);

                        auto thumbIt = thumbCache.find(item.path);
                        if (thumbIt != thumbCache.end() && !thumbIt->second.buffer.Empty()) {
                            const ImageBuffer& tb = thumbIt->second.buffer;
                            const float innerPad = ScaleF(2);
                            const float availW = (std::max)(1.0f, wellRf.Width - innerPad * 2.0f);
                            const float availH = (std::max)(1.0f, wellRf.Height - innerPad * 2.0f);
                            const float scaleX = availW / static_cast<float>(tb.Width());
                            const float scaleY = availH / static_cast<float>(tb.Height());
                            const float fit = (std::min)(scaleX, scaleY);
                            const float drawW = static_cast<float>(tb.Width()) * fit;
                            const float drawH = static_cast<float>(tb.Height()) * fit;
                            const float drawX = wellRf.X + (wellRf.Width - drawW) * 0.5f;
                            const float drawY = wellRf.Y + (wellRf.Height - drawH) * 0.5f;

                            Gdiplus::GraphicsState thumbState = g.Save();
                            g.SetClip(&wellPath, Gdiplus::CombineModeIntersect);

                            Gdiplus::Bitmap tbBmp(
                                tb.Width(),
                                tb.Height(),
                                tb.Stride(),
                                PixelFormat32bppARGB,
                                const_cast<uint8_t*>(tb.Pixels()));
                            if (tbBmp.GetLastStatus() == Gdiplus::Ok) {
                                g.DrawImage(
                                    &tbBmp,
                                    Gdiplus::RectF(drawX, drawY, drawW, drawH),
                                    0.0f,
                                    0.0f,
                                    static_cast<float>(tb.Width()),
                                    static_cast<float>(tb.Height()),
                                    Gdiplus::UnitPixel);
                            }
                            g.Restore(thumbState);
                        }

                        if (item.isVideo) {
                            // Small play badge, bottom-left of the thumbnail well.
                            const float d = ScaleF(26);
                            const float bx = wellRf.X + ScaleF(8);
                            const float by = wellRf.Y + wellRf.Height - ScaleF(8) - d;
                            Gdiplus::SolidBrush badgeBg(Gdiplus::Color(200, 20, 22, 26));
                            g.FillEllipse(&badgeBg, bx, by, d, d);
                            Gdiplus::SolidBrush tri(theme::ToGdiplusColor(theme::kTextPrimary));
                            Gdiplus::PointF play[3] = {
                                {bx + d * 0.38f, by + d * 0.28f},
                                {bx + d * 0.38f, by + d * 0.72f},
                                {bx + d * 0.74f, by + d * 0.50f},
                            };
                            g.FillPolygon(&tri, play, 3);
                        }

                        if (item.edited && !item.isVideo) {
                            // Small accent pencil badge, bottom-left of the thumbnail well:
                            // the image was saved by the editor.
                            const float d = ScaleF(22);
                            const float bx = wellRf.X + ScaleF(8);
                            const float by = wellRf.Y + wellRf.Height - ScaleF(8) - d;
                            Gdiplus::SolidBrush badgeBg(theme::ToGdiplusColor(theme::kAccent, 225));
                            g.FillEllipse(&badgeBg, bx, by, d, d);
                            Gdiplus::Pen pencil(Gdiplus::Color(255, 255, 255, 255), d * 0.15f);
                            pencil.SetStartCap(Gdiplus::LineCapTriangle);
                            pencil.SetEndCap(Gdiplus::LineCapFlat);
                            g.DrawLine(&pencil, bx + d * 0.33f, by + d * 0.67f, bx + d * 0.69f, by + d * 0.31f);
                        }

                        // Timestamp footer (1 line)
                        const Gdiplus::RectF footerRf(
                            cardRf.X + ScaleF(8),
                            wellRf.Y + wellRf.Height,
                            (std::max)(10.0f, cardRf.Width - ScaleF(16)),
                            static_cast<float>(Scale(kCardFooterHeightDip)));
                        const std::wstring tsText = FormatCaptureTimestamp(item.modifiedTime);
                        Gdiplus::SolidBrush tsBrush(theme::ToGdiplusColor(
                            selected ? theme::kTextPrimary : theme::kTextSecondary));
                        g.DrawString(tsText.c_str(), -1, &tsFont, footerRf, &tsFmt, &tsBrush);

                        // Card border (2px accent when selected, 1px subtle otherwise)
                        if (selected) {
                            const float penW = 2.0f * dpiScale;
                            const float half = penW * 0.5f;
                            Gdiplus::GraphicsPath selPath;
                            theme::AddRoundedRect(
                                selPath,
                                cardRf.X + half,
                                cardRf.Y + half,
                                cardRf.Width - penW,
                                cardRf.Height - penW,
                                (std::max)(1.0f, cardRadius - half));
                            Gdiplus::Pen selPen(theme::ToGdiplusColor(theme::kAccent), penW);
                            g.DrawPath(&selPen, &selPath);

                            // Small top-right circular checkmark badge
                            const float badgeSize = ScaleF(18);
                            const float badgeX = cardRf.X + cardRf.Width - ScaleF(8) - badgeSize;
                            const float badgeY = cardRf.Y + ScaleF(8);
                            Gdiplus::SolidBrush haloBrush(Gdiplus::Color(210, 20, 22, 26));
                            g.FillEllipse(&haloBrush, badgeX - 1.5f * dpiScale, badgeY - 1.5f * dpiScale, badgeSize + 3.0f * dpiScale, badgeSize + 3.0f * dpiScale);
                            Gdiplus::SolidBrush badgeBrush(theme::ToGdiplusColor(theme::kAccent));
                            g.FillEllipse(&badgeBrush, badgeX, badgeY, badgeSize, badgeSize);

                            Gdiplus::Pen checkPen(theme::ToGdiplusColor(theme::kTextPrimary), 1.8f * dpiScale);
                            checkPen.SetStartCap(Gdiplus::LineCapRound);
                            checkPen.SetEndCap(Gdiplus::LineCapRound);
                            checkPen.SetLineJoin(Gdiplus::LineJoinRound);
                            Gdiplus::PointF chk[3] = {
                                {badgeX + badgeSize * 0.27f, badgeY + badgeSize * 0.52f},
                                {badgeX + badgeSize * 0.44f, badgeY + badgeSize * 0.69f},
                                {badgeX + badgeSize * 0.74f, badgeY + badgeSize * 0.34f},
                            };
                            g.DrawLines(&checkPen, chk, 3);
                        } else {
                            Gdiplus::GraphicsPath borderPath;
                            theme::AddRoundedRect(
                                borderPath,
                                cardRf.X + 0.5f,
                                cardRf.Y + 0.5f,
                                cardRf.Width - 1.0f,
                                cardRf.Height - 1.0f,
                                (std::max)(1.0f, cardRadius - 0.5f));
                            Gdiplus::Pen borderPen(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
                            g.DrawPath(&borderPen, &borderPath);
                        }
                    }

                    // Slim custom scrollbar
                    RECT trackRc{};
                    RECT thumbRc{};
                    if (GetScrollbarRects(trackRc, thumbRc, m)) {
                        const Gdiplus::RectF thumbRf = theme::ToGdiplusRectF(thumbRc);
                        Gdiplus::GraphicsPath thumbPath;
                        theme::AddRoundedRect(thumbPath, thumbRf, thumbRf.Width * 0.5f);
                        Gdiplus::Color thumbColor(170, 100, 116, 139);
                        if (draggingScrollbar) {
                            thumbColor = Gdiplus::Color(235, 148, 163, 184);
                        } else if (hoveredScrollbar) {
                            thumbColor = Gdiplus::Color(210, 125, 140, 160);
                        }
                        Gdiplus::SolidBrush thumbBrush(thumbColor);
                        g.FillPath(&thumbBrush, &thumbPath);
                    }
                }

                // Brief subtle copy toast overlay
                if (showToast && !toastText.empty()) {
                    const float pillW = ScaleF(136);
                    const float pillH = ScaleF(30);
                    const float pillX = (static_cast<float>(clientW) - pillW) * 0.5f;
                    const float pillY = static_cast<float>(clientH) - pillH - ScaleF(14);
                    const Gdiplus::RectF pillRf(pillX, pillY, pillW, pillH);

                    Gdiplus::GraphicsPath pillPath;
                    theme::AddRoundedRect(pillPath, pillRf, pillH * 0.5f);
                    Gdiplus::SolidBrush pillBg(Gdiplus::Color(235, 24, 30, 41));
                    g.FillPath(&pillBg, &pillPath);
                    Gdiplus::Pen pillBorder(Gdiplus::Color(200, 34, 197, 94), 1.0f * dpiScale);
                    g.DrawPath(&pillBorder, &pillPath);

                    // Green check icon
                    const float iconCx = pillX + ScaleF(16);
                    const float iconCy = pillY + pillH * 0.5f;
                    Gdiplus::Pen chkPen(theme::ToGdiplusColor(theme::kSuccess), 1.8f * dpiScale);
                    chkPen.SetStartCap(Gdiplus::LineCapRound);
                    chkPen.SetEndCap(Gdiplus::LineCapRound);
                    chkPen.SetLineJoin(Gdiplus::LineJoinRound);
                    Gdiplus::PointF chk[3] = {
                        {iconCx - 4.0f * dpiScale, iconCy + 0.2f * dpiScale},
                        {iconCx - 1.2f * dpiScale, iconCy + 3.2f * dpiScale},
                        {iconCx + 4.2f * dpiScale, iconCy - 3.0f * dpiScale},
                    };
                    g.DrawLines(&chkPen, chk, 3);

                    Gdiplus::Font toastFont(memDC.get(), fontPill.get());
                    Gdiplus::SolidBrush toastBrush(theme::ToGdiplusColor(theme::kTextPrimary));
                    Gdiplus::StringFormat sf;
                    sf.SetAlignment(Gdiplus::StringAlignmentNear);
                    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                    const Gdiplus::RectF textRf(
                        pillX + ScaleF(26),
                        pillY,
                        pillW - ScaleF(34),
                        pillH);
                    g.DrawString(toastText.c_str(), -1, &toastFont, textRf, &sf, &toastBrush);
                }

                g.Restore(vpState);
            }

            // 2. Compact header (44 DIPs)
            {
                const int headerH = Scale(kHeaderHeightDip);
                Gdiplus::SolidBrush headerBg(theme::ToGdiplusColor(theme::kBgWindow));
                g.FillRectangle(&headerBg, 0, 0, clientW, headerH);

                // Subtle bottom divider
                Gdiplus::Pen dividerPen(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
                g.DrawLine(
                    &dividerPen,
                    0.0f,
                    static_cast<float>(headerH - 1),
                    static_cast<float>(clientW),
                    static_cast<float>(headerH - 1));

                // Left: Pellic title
                const int padLeft = Scale(kHeaderPadLeftDip);
                const RECT firstBtnRc = GetHeaderButtonRect(0);
                const float titleMaxRight = static_cast<float>((std::max)(padLeft + 40, static_cast<int>(firstBtnRc.left) - Scale(8)));

                Gdiplus::Font titleFont(memDC.get(), fontTitle.get());
                Gdiplus::SolidBrush titleBrush(theme::ToGdiplusColor(theme::kTextPrimary));
                Gdiplus::StringFormat titleFmt;
                titleFmt.SetAlignment(Gdiplus::StringAlignmentNear);
                titleFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                const Gdiplus::RectF titleRf(
                    static_cast<float>(padLeft),
                    0.0f,
                    titleMaxRight - static_cast<float>(padLeft),
                    static_cast<float>(headerH));
                g.DrawString(L"Pellic", -1, &titleFont, titleRf, &titleFmt, &titleBrush);

                // Compact selection count pill only when >= 2 items selected
                if (selectedPaths.size() >= 2) {
                    Gdiplus::RectF measuredTitle;
                    g.MeasureString(L"Pellic", -1, &titleFont, titleRf, &titleFmt, &measuredTitle);

                    wchar_t countBuf[16]{};
                    std::swprintf(countBuf, std::size(countBuf), L"%zu", selectedPaths.size());

                    Gdiplus::Font pillFont(memDC.get(), fontPill.get());
                    Gdiplus::StringFormat pillFmt;
                    pillFmt.SetAlignment(Gdiplus::StringAlignmentCenter);
                    pillFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);

                    Gdiplus::RectF measuredNum;
                    g.MeasureString(countBuf, -1, &pillFont, Gdiplus::PointF(0.0f, 0.0f), &measuredNum);

                    const float pillH = ScaleF(18);
                    const float pillW = (std::max)(pillH, measuredNum.Width + ScaleF(10));
                    const float pillX = measuredTitle.X + measuredTitle.Width + ScaleF(8);
                    const float pillY = (static_cast<float>(headerH) - pillH) * 0.5f;

                    if (pillX + pillW <= titleMaxRight) {
                        const Gdiplus::RectF countRf(pillX, pillY, pillW, pillH);
                        Gdiplus::GraphicsPath countPath;
                        theme::AddRoundedRect(countPath, countRf, pillH * 0.5f);
                        Gdiplus::SolidBrush countBg(theme::ToGdiplusColor(theme::kAccent));
                        g.FillPath(&countBg, &countPath);

                        Gdiplus::SolidBrush countText(theme::ToGdiplusColor(theme::kTextPrimary));
                        g.DrawString(countBuf, -1, &pillFont, countRf, &pillFmt, &countText);
                    }
                }

                // Right: crisp icon buttons
                for (int i = 0; i < static_cast<int>(HeaderButton::Count); ++i) {
                    const RECT btnRc = GetHeaderButtonRect(i);
                    const bool isHovered = (hoveredHeaderBtn == i);
                    const bool isPressed = (pressedHeaderBtn == i) && isHovered;
                    DrawHeaderIcons(g, i, btnRc, isHovered, isPressed);
                }
            }
        }

        ::SelectObject(memDC.get(), oldBmp);
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case kMsgThumbnailReady: {
                auto* result = reinterpret_cast<ThumbnailLoadResult*>(lParam);
                if (!result) {
                    return 0;
                }
                if (result->generation == thumbGeneration) {
                    ApplyThumbnailResult(*result);
                }
                delete result;
                return 0;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = ::BeginPaint(hwnd, &ps);
                RenderToBackBuffer(hdc);
                if (!backBuffer.Empty()) {
                    UniqueHDC memDC(::CreateCompatibleDC(hdc));
                    if (memDC) {
                        HGDIOBJ old = ::SelectObject(memDC.get(), backBuffer.Bitmap());
                        ::BitBlt(hdc, 0, 0, clientW, clientH, memDC.get(), 0, 0, SRCCOPY);
                        ::SelectObject(memDC.get(), old);
                    }
                }
                ::EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_SIZE: {
                clientW = LOWORD(lParam);
                clientH = HIWORD(lParam);
                backBuffer.Reset();
                ClampScrollY();
                UpdateTooltipRectsAndText();
                Invalidate();
                return 0;
            }

            case WM_DPICHANGED: {
                const UINT newDpi = HIWORD(wParam);
                if (newDpi > 0) {
                    dpiScale = static_cast<float>(newDpi) / 96.0f;
                } else {
                    dpiScale = GetWindowDpiScale(hwnd);
                }
                RecreateFonts();
                const auto* suggested = reinterpret_cast<const RECT*>(lParam);
                if (suggested) {
                    ::SetWindowPos(
                        hwnd,
                        nullptr,
                        suggested->left,
                        suggested->top,
                        suggested->right - suggested->left,
                        suggested->bottom - suggested->top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                }
                UpdateTooltipRectsAndText();
                Invalidate();
                return 0;
            }

            case WM_MOUSEMOVE: {
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);

                if (!cursorInside) {
                    cursorInside = true;
                    PauseAutoHideTimer();
                }
                ArmMouseLeaveTracking();

                if (draggingWindow) {
                    POINT cur{};
                    if (::GetCursorPos(&cur)) {
                        const int dx = cur.x - dragWindowStartCursor.x;
                        const int dy = cur.y - dragWindowStartCursor.y;
                        if (dx != 0 || dy != 0) {
                            userDraggedWindow = true;
                        }
                        ::SetWindowPos(
                            hwnd,
                            nullptr,
                            dragWindowStartRect.left + dx,
                            dragWindowStartRect.top + dy,
                            0,
                            0,
                            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    return 0;
                }

                if (draggingScrollbar) {
                    const GridMetrics m = ComputeGridMetrics();
                    RECT track{};
                    RECT thumb{};
                    if (GetScrollbarRects(track, thumb, m)) {
                        const int trackH = (std::max)(1, static_cast<int>(track.bottom - track.top));
                        const int thumbH = static_cast<int>(thumb.bottom - thumb.top);
                        const int movable = (std::max)(1, trackH - thumbH);
                        const int dy = y - dragScrollStartY;
                        const int newScroll = dragScrollInitialScrollY +
                            static_cast<int>(std::lround(static_cast<double>(dy) * static_cast<double>(m.maxScrollY) / static_cast<double>(movable)));
                        scrollY = std::clamp(newScroll, 0, m.maxScrollY);
                        Invalidate();
                    }
                    return 0;
                }

                if (mouseDownCardIndex >= 0) {
                    const int threshX = (std::max)(5, ::GetSystemMetrics(SM_CXDRAG));
                    const int threshY = (std::max)(5, ::GetSystemMetrics(SM_CYDRAG));
                    if (std::abs(x - mouseDownPt.x) >= threshX || std::abs(y - mouseDownPt.y) >= threshY) {
                        mouseDownCardIndex = -1;
                        deferSingleSelectIndex = -1;
                        if (::GetCapture() == hwnd) {
                            ::ReleaseCapture();
                        }

                        const std::vector<std::wstring> dragPaths = GatherSelectedPathsInOrder();
                        if (!dragPaths.empty()) {
                            isDraggingOle = true;
                            PauseAutoHideTimer();
                            {
                                OleInitScope oleScope;
                                (void)StartFileDragDrop(dragPaths);
                            }
                            if (!::IsWindow(hwnd)) {
                                return 0;
                            }
                            isDraggingOle = false;
                            hoveredHeaderBtn = -1;
                            hoveredCardIndex = -1;
                            hoveredEmptyBtn = false;
                            hoveredScrollbar = false;
                            UpdateCursorInsideState();
                            if (!cursorInside) {
                                MaybeStartAutoHideTimer((std::min)(owner ? owner->autoHideMs_ : 7000u, kLeaveAutoHideCapMs));
                            }
                            Invalidate();
                        }
                        return 0;
                    }
                }

                bool needRepaint = false;
                const int newHeaderBtn = (y < Scale(kHeaderHeightDip)) ? HitTestHeaderButton(x, y) : -1;
                if (newHeaderBtn != hoveredHeaderBtn) {
                    hoveredHeaderBtn = newHeaderBtn;
                    needRepaint = true;
                }

                const bool newScrollHover = HitTestScrollbar(x, y);
                if (newScrollHover != hoveredScrollbar) {
                    hoveredScrollbar = newScrollHover;
                    needRepaint = true;
                }

                int newCardHover = -1;
                bool newEmptyHover = false;
                if (y >= Scale(kHeaderHeightDip) && !newScrollHover) {
                    if (items.empty()) {
                        const RECT btnRc = GetEmptyCaptureButtonRect();
                        const POINT pt{x, y};
                        newEmptyHover = (::PtInRect(&btnRc, pt) != FALSE);
                    } else {
                        newCardHover = HitTestCard(x, y);
                    }
                }
                if (newCardHover != hoveredCardIndex || newEmptyHover != hoveredEmptyBtn) {
                    hoveredCardIndex = newCardHover;
                    hoveredEmptyBtn = newEmptyHover;
                    needRepaint = true;
                }

                if (needRepaint) {
                    Invalidate();
                }
                return 0;
            }

            case WM_MOUSELEAVE: {
                trackingMouseLeave = false;
                cursorInside = false;
                if (hoveredHeaderBtn != -1 || hoveredCardIndex != -1 || hoveredEmptyBtn || hoveredScrollbar) {
                    hoveredHeaderBtn = -1;
                    hoveredCardIndex = -1;
                    hoveredEmptyBtn = false;
                    hoveredScrollbar = false;
                    Invalidate();
                }
                const UINT baseMs = owner ? owner->autoHideMs_ : 7000u;
                MaybeStartAutoHideTimer((std::min)(baseMs, kLeaveAutoHideCapMs));
                return 0;
            }

            case WM_LBUTTONDOWN: {
                ::SetFocus(hwnd);
                PauseAutoHideTimer();
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);

                const int headerH = Scale(kHeaderHeightDip);
                if (y < headerH) {
                    HandleHeaderLButtonDown(x, y);
                    return 0;
                }

                bool onThumb = false;
                if (HitTestScrollbar(x, y, &onThumb)) {
                    const GridMetrics m = ComputeGridMetrics();
                    RECT track{};
                    RECT thumb{};
                    if (GetScrollbarRects(track, thumb, m)) {
                        if (!onThumb) {
                            const int trackH = (std::max)(1, static_cast<int>(track.bottom - track.top));
                            const int thumbH = static_cast<int>(thumb.bottom - thumb.top);
                            const int movable = (std::max)(1, trackH - thumbH);
                            const int targetThumbTop = std::clamp(y - thumbH / 2 - static_cast<int>(track.top), 0, movable);
                            scrollY = static_cast<int>(std::lround(
                                static_cast<double>(targetThumbTop) * static_cast<double>(m.maxScrollY) / static_cast<double>(movable)));
                            scrollY = std::clamp(scrollY, 0, m.maxScrollY);
                            Invalidate();
                        }
                        draggingScrollbar = true;
                        dragScrollStartY = y;
                        dragScrollInitialScrollY = scrollY;
                        ::SetCapture(hwnd);
                        Invalidate();
                        return 0;
                    }
                }

                if (items.empty()) {
                    const RECT btnRc = GetEmptyCaptureButtonRect();
                    const POINT pt{x, y};
                    if (::PtInRect(&btnRc, pt)) {
                        pressedEmptyBtn = true;
                        ::SetCapture(hwnd);
                        Invalidate();
                    }
                    return 0;
                }

                const int hitIdx = HitTestCard(x, y);
                if (hitIdx >= 0) {
                    const bool ctrl = ((wParam & MK_CONTROL) != 0) || ((::GetKeyState(VK_CONTROL) & 0x8000) != 0);
                    const bool shift = ((wParam & MK_SHIFT) != 0) || ((::GetKeyState(VK_SHIFT) & 0x8000) != 0);
                    const std::wstring& hitPath = items[static_cast<size_t>(hitIdx)].path;

                    if (ctrl) {
                        if (IsSelected(hitPath)) {
                            selectedPaths.erase(hitPath);
                        } else {
                            selectedPaths.insert(hitPath);
                        }
                        anchorIndex = hitIdx;
                        deferSingleSelectIndex = -1;
                    } else if (shift) {
                        const int anchor = (anchorIndex >= 0 && static_cast<size_t>(anchorIndex) < items.size())
                            ? anchorIndex
                            : hitIdx;
                        const int lo = (std::min)(anchor, hitIdx);
                        const int hi = (std::max)(anchor, hitIdx);
                        selectedPaths.clear();
                        for (int idx = lo; idx <= hi; ++idx) {
                            selectedPaths.insert(items[static_cast<size_t>(idx)].path);
                        }
                        deferSingleSelectIndex = -1;
                    } else {
                        if (IsSelected(hitPath)) {
                            // Defer collapsing multi-selection until LBUTTONUP so dragging moves all selected items.
                            deferSingleSelectIndex = hitIdx;
                        } else {
                            selectedPaths.clear();
                            selectedPaths.insert(hitPath);
                            anchorIndex = hitIdx;
                            deferSingleSelectIndex = -1;
                        }
                    }

                    mouseDownCardIndex = hitIdx;
                    mouseDownPt = POINT{x, y};
                    ::SetCapture(hwnd);
                    Invalidate();
                } else {
                    if (!selectedPaths.empty()) {
                        selectedPaths.clear();
                        Invalidate();
                    }
                    deferSingleSelectIndex = -1;
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);

                // Snapshot and reset press/drag state before ReleaseCapture() because
                // ReleaseCapture() synchronously triggers WM_CAPTURECHANGED.
                const bool wasDraggingWindow = draggingWindow;
                const bool wasDraggingScrollbar = draggingScrollbar;
                const int releasedHeaderBtn = pressedHeaderBtn;
                const bool wasPressedEmptyBtn = pressedEmptyBtn;
                const int deferredSingleIdx = deferSingleSelectIndex;

                draggingWindow = false;
                draggingScrollbar = false;
                pressedHeaderBtn = -1;
                pressedEmptyBtn = false;
                mouseDownCardIndex = -1;
                deferSingleSelectIndex = -1;

                if (::GetCapture() == hwnd) {
                    ::ReleaseCapture();
                }

                if (wasDraggingWindow) {
                    return 0;
                }

                if (wasDraggingScrollbar) {
                    Invalidate();
                    return 0;
                }

                if (releasedHeaderBtn >= 0) {
                    const int hitBtn = (y < Scale(kHeaderHeightDip)) ? HitTestHeaderButton(x, y) : -1;
                    Invalidate();
                    if (hitBtn == releasedHeaderBtn) {
                        InvokeHeaderButtonAction(static_cast<HeaderButton>(releasedHeaderBtn));
                    }
                    return 0;
                }

                if (wasPressedEmptyBtn) {
                    const RECT btnRc = GetEmptyCaptureButtonRect();
                    const POINT pt{x, y};
                    Invalidate();
                    if (::PtInRect(&btnRc, pt)) {
                        auto cb = callbacks.onRequestCapture;
                        if (cb) {
                            cb();
                        }
                    }
                    return 0;
                }

                if (deferredSingleIdx >= 0 &&
                    static_cast<size_t>(deferredSingleIdx) < items.size()) {
                    const std::wstring singlePath = items[static_cast<size_t>(deferredSingleIdx)].path;
                    selectedPaths.clear();
                    selectedPaths.insert(singlePath);
                    anchorIndex = deferredSingleIdx;
                    Invalidate();
                }

                return 0;
            }

            case WM_LBUTTONDBLCLK: {
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);
                if (y < Scale(kHeaderHeightDip)) {
                    ::SetFocus(hwnd);
                    PauseAutoHideTimer();
                    HandleHeaderLButtonDown(x, y);
                    return 0;
                }
                if (items.empty()) {
                    const RECT btnRc = GetEmptyCaptureButtonRect();
                    const POINT pt{x, y};
                    if (::PtInRect(&btnRc, pt)) {
                        ::SetFocus(hwnd);
                        PauseAutoHideTimer();
                        pressedEmptyBtn = true;
                        ::SetCapture(hwnd);
                        Invalidate();
                        return 0;
                    }
                }
                const int hitIdx = HitTestCard(x, y);
                if (hitIdx >= 0 && static_cast<size_t>(hitIdx) < items.size()) {
                    OpenItem(items[static_cast<size_t>(hitIdx)].path);
                }
                return 0;
            }

            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const int step = Scale(48);
                const int offset = static_cast<int>(
                    std::lround(static_cast<double>(delta) / static_cast<double>(WHEEL_DELTA) * static_cast<double>(step)));
                const int prevScroll = scrollY;
                scrollY -= offset;
                ClampScrollY();
                if (scrollY != prevScroll) {
                    POINT pt{};
                    if (::GetCursorPos(&pt) && ::ScreenToClient(hwnd, &pt)) {
                        hoveredCardIndex = HitTestCard(pt.x, pt.y);
                    }
                    Invalidate();
                }
                return 0;
            }

            case WM_CONTEXTMENU: {
                int screenCoordX = GET_X_LPARAM(lParam);
                int screenCoordY = GET_Y_LPARAM(lParam);
                int targetIdx = -1;

                if (screenCoordX == -1 && screenCoordY == -1) {
                    for (size_t i = 0; i < items.size(); ++i) {
                        if (IsSelected(items[i].path)) {
                            targetIdx = static_cast<int>(i);
                            break;
                        }
                    }
                    if (targetIdx < 0) {
                        return 0;
                    }
                    const GridMetrics m = ComputeGridMetrics();
                    const RECT cardRc = GetCardRect(static_cast<size_t>(targetIdx), m);
                    POINT pt{(cardRc.left + cardRc.right) / 2, (cardRc.top + cardRc.bottom) / 2};
                    ::ClientToScreen(hwnd, &pt);
                    screenCoordX = pt.x;
                    screenCoordY = pt.y;
                } else {
                    POINT clientPt{screenCoordX, screenCoordY};
                    ::ScreenToClient(hwnd, &clientPt);
                    targetIdx = HitTestCard(clientPt.x, clientPt.y);
                    if (targetIdx < 0) {
                        return 0;
                    }
                    const std::wstring& hitPath = items[static_cast<size_t>(targetIdx)].path;
                    if (!IsSelected(hitPath)) {
                        selectedPaths.clear();
                        selectedPaths.insert(hitPath);
                        anchorIndex = targetIdx;
                        Invalidate();
                    }
                }

                const std::wstring primaryPath = PrimarySelectedPath();
                if (primaryPath.empty()) {
                    return 0;
                }

                UniqueHMenu menu(::CreatePopupMenu());
                if (!menu) {
                    return 0;
                }
                const bool primaryIsVideo = IsVideoPath(primaryPath);
                ::AppendMenuW(menu.get(), MF_STRING, kCmdEdit, UiText(primaryIsVideo ? UiTextId::GalleryMenuPlay : UiTextId::GalleryMenuEdit));
                ::AppendMenuW(menu.get(), MF_STRING, kCmdCopyImage, UiText(primaryIsVideo ? UiTextId::GalleryMenuCopyFile : UiTextId::GalleryMenuCopyImage));
                ::AppendMenuW(menu.get(), MF_STRING, kCmdShowInExplorer, UiText(UiTextId::GalleryMenuShowInExplorer));
                ::AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
                ::AppendMenuW(menu.get(), MF_STRING, kCmdDelete, UiText(UiTextId::GalleryMenuDelete));
                ::SetMenuDefaultItem(menu.get(), kCmdEdit, FALSE);

                inContextMenu = true;
                PauseAutoHideTimer();
                const UINT cmd = static_cast<UINT>(::TrackPopupMenuEx(
                    menu.get(),
                    TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                    screenCoordX,
                    screenCoordY,
                    hwnd,
                    nullptr));
                if (!::IsWindow(hwnd)) {
                    return 0;
                }
                inContextMenu = false;

                switch (cmd) {
                    case kCmdEdit: {
                        OpenItem(primaryPath);
                        return 0;
                    }
                    case kCmdCopyImage:
                        CopyPrimaryImageToClipboard();
                        break;
                    case kCmdShowInExplorer:
                        OpenFolderInExplorer(std::filesystem::path(primaryPath).parent_path().wstring(), primaryPath);
                        break;
                    case kCmdDelete:
                        DeleteSelectedItems();
                        break;
                    default:
                        break;
                }

                UpdateCursorInsideState();
                if (!cursorInside) {
                    const UINT baseMs = owner ? owner->autoHideMs_ : 7000u;
                    MaybeStartAutoHideTimer((std::min)(baseMs, kLeaveAutoHideCapMs));
                }
                return 0;
            }

            case WM_KEYDOWN: {
                const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (wParam == VK_ESCAPE) {
                    if (owner) {
                        owner->HideAndRelease();
                    }
                    return 0;
                }
                if (ctrl && wParam == 'C') {
                    CopyPrimaryImageToClipboard();
                    return 0;
                }
                if (ctrl && wParam == 'A') {
                    selectedPaths.clear();
                    for (const auto& item : items) {
                        selectedPaths.insert(item.path);
                    }
                    if (!items.empty() && anchorIndex < 0) {
                        anchorIndex = 0;
                    }
                    Invalidate();
                    return 0;
                }
                if (wParam == VK_DELETE) {
                    DeleteSelectedItems();
                    return 0;
                }
                if (wParam == VK_RETURN) {
                    const std::wstring primaryPath = PrimarySelectedPath();
                    OpenItem(primaryPath);
                    return 0;
                }
                break;
            }

            case WM_TIMER: {
                if (wParam == kTimerAutoHide) {
                    PauseAutoHideTimer();
                    UpdateCursorInsideState();
                    if (!cursorInside &&
                        !isDraggingOle &&
                        !inContextMenu &&
                        !draggingWindow &&
                        !draggingScrollbar &&
                        (!owner || !owner->IsPinned())) {
                        if (owner) {
                            owner->HideAndRelease();
                        }
                    }
                    return 0;
                }
                if (wParam == kTimerToast) {
                    ::KillTimer(hwnd, kTimerToast);
                    showToast = false;
                    toastText.clear();
                    Invalidate();
                    return 0;
                }
                break;
            }

            case WM_CAPTURECHANGED: {
                draggingWindow = false;
                draggingScrollbar = false;
                pressedHeaderBtn = -1;
                pressedEmptyBtn = false;
                mouseDownCardIndex = -1;
                deferSingleSelectIndex = -1;
                Invalidate();
                return 0;
            }

            case WM_CLOSE: {
                if (owner) {
                    owner->HideAndRelease();
                }
                return 0;
            }

            default:
                break;
        }
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
};

GalleryWindow::GalleryWindow() = default;

GalleryWindow::~GalleryWindow() {
    if (!impl_) {
        return;
    }
    impl_->releasing = true;
    // Stop the worker while the HWND is alive so queued results are drained, not leaked.
    impl_->StopWorker();
    if (impl_->hwnd) {
        ::KillTimer(impl_->hwnd, kTimerAutoHide);
        ::KillTimer(impl_->hwnd, kTimerToast);
    }
    if (impl_->tooltipHwnd && ::IsWindow(impl_->tooltipHwnd)) {
        ::DestroyWindow(impl_->tooltipHwnd);
        impl_->tooltipHwnd = nullptr;
    }
    if (impl_->hwnd && ::IsWindow(impl_->hwnd)) {
        ::DestroyWindow(impl_->hwnd);
        impl_->hwnd = nullptr;
    }
    impl_->items.clear();
    impl_->selectedPaths.clear();
    impl_->thumbCache.clear();
    impl_->backBuffer.Reset();
    impl_->gdipScope.reset();
    impl_.reset();
}

bool GalleryWindow::Show(
    HINSTANCE hInst,
    HWND ownerHwnd,
    const GalleryCallbacks& callbacks,
    bool startAutoHideTimer,
    const std::wstring& highlightPath) {
    if (impl_ && impl_->hwnd && ::IsWindow(impl_->hwnd)) {
        impl_->callbacks = callbacks;
        impl_->autoHideRequested = startAutoHideTimer;
        if (!impl_->userDraggedWindow) {
            impl_->DockToPrimaryBottomRight();
        }
        impl_->PruneAndRefreshItems(highlightPath, highlightPath.empty());
        impl_->EnsureWorkerStarted();
        if (startAutoHideTimer && autoHideMs_ > 0) {
            impl_->UpdateCursorInsideState();
            impl_->MaybeStartAutoHideTimer(autoHideMs_);
        } else {
            impl_->PauseAutoHideTimer();
        }
        ::ShowWindow(impl_->hwnd, startAutoHideTimer ? SW_SHOWNA : SW_SHOW);
        if (!startAutoHideTimer) {
            ::SetForegroundWindow(impl_->hwnd);
        }
        ::UpdateWindow(impl_->hwnd);
        return true;
    }

    if (!hInst) {
        hInst = ::GetModuleHandleW(nullptr);
    }
    if (!Impl::RegisterGalleryClass(hInst)) {
        return false;
    }

    auto state = std::make_unique<Impl>();
    state->owner = this;
    state->hInst = hInst;
    state->callbacks = callbacks;
    state->autoHideRequested = startAutoHideTimer;
    state->gdipScope.emplace();
    if (!state->gdipScope->IsActive()) {
        return false;
    }

    // Always dock on the primary display's bottom-right work area.
    HMONITOR monitor = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!::GetMonitorInfoW(monitor, &mi)) {
        mi.rcWork = RECT{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
    }

    // Place initially near the target monitor's bottom-right so GetDpiForWindow returns that monitor's DPI.
    const int probeX = (std::max)(static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right) - 32);
    const int probeY = (std::max)(static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom) - 32);

    HWND created = ::CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kGalleryWindowClass,
        L"Pellic",
        WS_POPUP | WS_CLIPCHILDREN,
        probeX,
        probeY,
        16,
        16,
        ownerHwnd,
        nullptr,
        hInst,
        state.get());
    if (!created) {
        return false;
    }

    EnableDarkRoundedWindow(created, true);

    state->dpiScale = GetWindowDpiScale(created);
    state->RecreateFonts();

    const int widthPx = ScaleDip(kWindowWidthDip, state->dpiScale);
    const int heightPx = ScaleDip(kWindowHeightDip, state->dpiScale);
    const int marginPx = ScaleDip(kWorkAreaMarginDip, state->dpiScale);

    const int workW = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
    const int workH = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
    const int finalW = (std::min)(widthPx, (std::max)(200, workW));
    const int finalH = (std::min)(heightPx, (std::max)(200, workH));

    const int finalX = (std::max)(
        static_cast<int>(mi.rcWork.left),
        static_cast<int>(mi.rcWork.right) - finalW - marginPx);
    const int finalY = (std::max)(
        static_cast<int>(mi.rcWork.top),
        static_cast<int>(mi.rcWork.bottom) - finalH - marginPx);

    ::SetWindowPos(
        created,
        HWND_TOPMOST,
        finalX,
        finalY,
        finalW,
        finalH,
        SWP_NOACTIVATE);

    RECT clientRc{};
    ::GetClientRect(created, &clientRc);
    state->clientW = clientRc.right - clientRc.left;
    state->clientH = clientRc.bottom - clientRc.top;

    state->InitTooltips();
    state->PruneAndRefreshItems(highlightPath, highlightPath.empty());
    state->EnsureWorkerStarted();
    state->RenderFirstFrame();

    impl_ = std::move(state);

    ::ShowWindow(impl_->hwnd, startAutoHideTimer ? SW_SHOWNA : SW_SHOW);
    if (!startAutoHideTimer) {
        ::SetForegroundWindow(impl_->hwnd);
    }
    ::UpdateWindow(impl_->hwnd);

    impl_->UpdateCursorInsideState();
    if (impl_->cursorInside) {
        impl_->ArmMouseLeaveTracking();
    } else if (startAutoHideTimer && autoHideMs_ > 0) {
        impl_->MaybeStartAutoHideTimer(autoHideMs_);
    }

    return true;
}

void GalleryWindow::Refresh(const std::wstring& highlightPath) {
    if (!impl_ || !impl_->hwnd || !::IsWindow(impl_->hwnd)) {
        return;
    }
    if (!impl_->userDraggedWindow) {
        impl_->DockToPrimaryBottomRight();
    }
    impl_->PruneAndRefreshItems(highlightPath, false);
}

void GalleryWindow::HideAndRelease() {
    if (!impl_ || impl_->releasing) {
        return;
    }
    impl_->releasing = true;

    std::unique_ptr<Impl> doomed = std::move(impl_);
    auto onHidden = std::move(doomed->callbacks.onHidden);

    doomed->StopWorker();

    if (doomed->hwnd) {
        ::KillTimer(doomed->hwnd, kTimerAutoHide);
        ::KillTimer(doomed->hwnd, kTimerToast);
    }
    if (doomed->tooltipHwnd && ::IsWindow(doomed->tooltipHwnd)) {
        ::DestroyWindow(doomed->tooltipHwnd);
        doomed->tooltipHwnd = nullptr;
    }
    if (doomed->hwnd && ::IsWindow(doomed->hwnd)) {
        ::DestroyWindow(doomed->hwnd);
        doomed->hwnd = nullptr;
    }

    doomed->items.clear();
    doomed->selectedPaths.clear();
    doomed->thumbCache.clear();
    doomed->backBuffer.Reset();
    doomed->fontTitle.reset();
    doomed->fontPill.reset();
    doomed->fontTimestamp.reset();
    doomed->fontButton.reset();
    doomed->gdipScope.reset();
    doomed.reset();

    if (onHidden) {
        onHidden();
    }
}

bool GalleryWindow::IsVisible() const noexcept {
    return impl_ && impl_->hwnd && ::IsWindow(impl_->hwnd) && ::IsWindowVisible(impl_->hwnd);
}

HWND GalleryWindow::Handle() const noexcept {
    return impl_ ? impl_->hwnd : nullptr;
}

void GalleryWindow::RefreshLanguage() noexcept {
    if (!impl_ || !impl_->hwnd || !::IsWindow(impl_->hwnd)) {
        return;
    }
    impl_->ApplyLanguage();
}

void GalleryWindow::SetAutoHideDurationMs(UINT ms) noexcept {
    autoHideMs_ = ms;
    if (impl_ && impl_->hwnd && ::IsWindow(impl_->hwnd)) {
        if (autoHideMs_ == 0) {
            impl_->PauseAutoHideTimer();
        } else if (!pinned_ && !impl_->cursorInside && impl_->autoHideRequested) {
            impl_->MaybeStartAutoHideTimer(autoHideMs_);
        }
    }
}

void GalleryWindow::SetPinned(bool pinned) noexcept {
    pinned_ = pinned;
    if (!impl_ || !impl_->hwnd || !::IsWindow(impl_->hwnd)) {
        return;
    }
    impl_->UpdateTooltipRectsAndText();
    impl_->Invalidate();
    if (pinned_) {
        impl_->PauseAutoHideTimer();
    } else {
        impl_->UpdateCursorInsideState();
        if (!impl_->cursorInside) {
            impl_->MaybeStartAutoHideTimer((std::min)(autoHideMs_, kLeaveAutoHideCapMs));
        }
    }
}

bool GalleryWindow::IsPinned() const noexcept {
    return pinned_;
}

size_t GalleryWindow::PendingThumbnailCount() const noexcept {
    return impl_ ? impl_->pendingThumbs.size() : 0;
}

std::vector<std::wstring> GalleryWindow::SelectedPaths() const {
    if (!impl_) {
        return {};
    }
    return impl_->GatherSelectedPathsInOrder();
}

}  // namespace pellic
