/// Styling Windows's windows is a bit tricky as the Windows API does not
/// provide a clear way to customize the window's appearance without messing other
/// things up. The following implementation uses a combination of Windows API calls
/// and custom window procedures to achieve the desired behavior (or at least,
/// as close as possible).

#ifdef _WIN32

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <memory>
#include <string>

#include "../webviewWindow.h"

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38 // Backdrop type attribute for Windows
#endif

#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1 /// No backdrop
#endif

#ifndef DWMSBT_MAINWINDOW
#define DWMSBT_MAINWINDOW 2 /// Mica
#endif

#ifndef DWMSBT_TRANSIENTWINDOW
#define DWMSBT_TRANSIENTWINDOW 3 /// Acrylic
#endif

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

#define WINDOWSTATE_UNKNOWN   0
#define WINDOWSTATE_MAXIMIZED 1
#define WINDOWSTATE_MINIMIZED 2
#define WINDOWSTATE_RESTORED  3

#define WINDOW_STYLE_PROC_ID 100


// -------- DPI-aware metrics ---------------------------------------------------------------------


/// Sizes (in physical pixels) used by the custom title bar replacement.
struct CaptionMetrics
{
    int resize; /// Height of the top resize band, centered on the top edge (matches the system resize border).
    int corner; /// How far the diagonal resize zones reach past the visible corner, along each edge.
    int btnW;   /// Width of a single caption button.
    int btnH;   /// Height of the caption buttons.
    UINT dpi;
};

/// GetDpiForWindow, loaded dynamically (Windows 10 1607+). Falls back to 96.
static UINT windowDpi(HWND hwnd)
{
    using Fn = UINT(WINAPI*)(HWND);
    static Fn fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
    UINT dpi = fn ? fn(hwnd) : 96;
    return dpi ? dpi : 96;
}

/// GetSystemMetricsForDpi, loaded dynamically (Windows 10 1607+). Falls back to GetSystemMetrics.
static int systemMetricForDpi(int index, UINT dpi)
{
    using Fn = int(WINAPI*)(int, UINT);
    static Fn fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi")));
    return fn ? fn(index, dpi) : GetSystemMetrics(index);
}

static CaptionMetrics captionMetrics(HWND hwnd)
{
    CaptionMetrics m;
    m.dpi = windowDpi(hwnd);
    const int padded = systemMetricForDpi(SM_CXPADDEDBORDER, m.dpi);
    m.resize = systemMetricForDpi(SM_CYSIZEFRAME, m.dpi) + padded;
    m.corner = MulDiv(5, m.dpi, 96);
    m.btnW = MulDiv(46, m.dpi, 96); // Windows 11 caption button width
    m.btnH = MulDiv(40, m.dpi, 96); // Matches the macOS unified compact title bar band
    return m;
}

/// Visible bounds of the window: the window rect without the invisible resize borders.
static RECT visibleFrame(HWND hwnd)
{
    RECT r;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        GetWindowRect(hwnd, &r);
    return r;
}

static bool isResizableWindow(HWND hwnd)
{
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_THICKFRAME) != 0;
}


// -------- Caption buttons (web content side) ----------------------------------------------------


/// Script that draws the caption buttons inside the page. The buttons are purely visual
/// (pointer-events: none): input is handled natively by the caption overlay window, which
/// pushes hover/pressed/maximized/active state through `window.__wvCaption.set()`.
///
/// Pages can:
///  - read `--webview-caption-buttons-width` / `--webview-caption-buttons-height` (set on :root)
///    to keep their own content clear of the buttons.
///  - set `--webview-caption-color` on :root to override the glyph color.
static const char* CAPTION_WIDGET_SCRIPT = R"JS(
(function (init) {
    if (window.top !== window) return;
    if (window.__wvCaption) { window.__wvCaption.set(init); return; }

    var state = init, host = null, btns = {};
    // Code points instead of literal glyphs or \u escapes, so the script stays pure ASCII.
    var G = String.fromCharCode;
    var GLYPHS = { min: G(0xE921), max: G(0xE922), restore: G(0xE923), close: G(0xE8BB) };
    var CSS =
        ':host{color-scheme:light dark}' +
        '.b{display:flex;align-items:center;justify-content:center;box-sizing:border-box;' +
            'width:var(--w);height:var(--h);font-family:"Segoe Fluent Icons","Segoe MDL2 Assets";' +
            'font-size:var(--f);line-height:1;color:var(--webview-caption-color,#1a1a1a);' +
            'transition:background-color 83ms linear,color 83ms linear}' +
        '@media (prefers-color-scheme:dark){.b{color:var(--webview-caption-color,#fff)}}' +
        ':host([data-theme=light]) .b{color:var(--webview-caption-color,#1a1a1a)}' +
        ':host([data-theme=dark]) .b{color:var(--webview-caption-color,#fff)}' +
        '.b.i{opacity:.45}' +
        '.b.h{background:rgba(128,128,128,.18);opacity:1}' +
        '.b.p{background:rgba(128,128,128,.32);opacity:1}' +
        '.b.c.h{background:#c42b1c;color:#fff}' +
        '.b.c.p{background:#c83c30;color:#fff}' +
        '.b.d{opacity:.3;background:transparent}';

    function build() {
        host = document.createElement('webview-caption');
        host.setAttribute('aria-hidden', 'true');
        host.style.cssText = 'all:initial;position:fixed;top:0;right:0;z-index:2147483647;' +
            'display:flex;pointer-events:none;user-select:none;-webkit-user-select:none;';
        var root = host.attachShadow({ mode: 'closed' });
        var style = document.createElement('style');
        style.textContent = CSS;
        root.appendChild(style);
        ['min', 'max', 'close'].forEach(function (k) {
            var el = document.createElement('div');
            root.appendChild(el);
            btns[k] = el;
        });
    }

    // Glyph theme from the page background behind the buttons. If it is transparent (the
    // window backdrop shows through), the system color scheme is used instead.
    function pageTheme() {
        var el = document.elementFromPoint(window.innerWidth - 1, 0);
        for (; el && el.nodeType === 1; el = el.parentElement) {
            var c = (getComputedStyle(el).backgroundColor.match(/[\d.]+/g) || []).map(Number);
            if (c.length >= 3 && (c.length < 4 || c[3] > 0.5))
                return (0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]) < 128 ? 'dark' : 'light';
        }
        return '';
    }

    function apply() {
        if (!host) return;
        var theme = pageTheme();
        if (theme) host.setAttribute('data-theme', theme); else host.removeAttribute('data-theme');
        var dpr = window.devicePixelRatio || 1;
        var w = state.w / dpr, h = state.h / dpr;
        host.style.setProperty('--w', w + 'px');
        host.style.setProperty('--h', h + 'px');
        host.style.setProperty('--f', (10 * state.dpi / 96 / dpr) + 'px');

        var rs = document.documentElement && document.documentElement.style;
        if (rs) {
            rs.setProperty('--webview-caption-buttons-width', (3 * w) + 'px');
            rs.setProperty('--webview-caption-buttons-height', h + 'px');
        }

        ['min', 'max', 'close'].forEach(function (k) {
            var disabled = (k === 'min' && !state.minOn) || (k === 'max' && !state.maxOn);
            btns[k].className = 'b' +
                (k === 'close' ? ' c' : '') +
                (!disabled && state.hover === k ? ' h' : '') +
                (!disabled && state.pressed === k ? ' p' : '') +
                (state.active ? '' : ' i') +
                (disabled ? ' d' : '');
        });
        btns.min.textContent = GLYPHS.min;
        btns.max.textContent = state.max ? GLYPHS.restore : GLYPHS.max;
        btns.close.textContent = GLYPHS.close;
    }

    function mount() {
        if (!window.__wvCaption) return;
        var root = document.documentElement;
        if (!root) return;
        if (!host) build();
        if (host.parentNode !== root) root.appendChild(host);
        apply();
    }

    window.__wvCaption = {
        set: function (s) { for (var k in s) state[k] = s[k]; mount(); },
        remove: function () {
            if (host) host.remove();
            host = null;
            var rs = document.documentElement && document.documentElement.style;
            if (rs) {
                rs.removeProperty('--webview-caption-buttons-width');
                rs.removeProperty('--webview-caption-buttons-height');
            }
            window.removeEventListener('resize', apply);
            delete window.__wvCaption;
        }
    };

    document.addEventListener('DOMContentLoaded', mount);
    window.addEventListener('load', mount);
    window.addEventListener('resize', apply);
    mount();
})
)JS";

/// Tracks the id of the document-created script so it can be removed later. Shared with the
/// async completion handler, which may run after the overlay has been destroyed.
struct CaptionScriptRegistration
{
    std::wstring id;
    bool removed = false;
};

/// Receives the id of a script registered with AddScriptToExecuteOnDocumentCreated.
class CaptionScriptAddedHandler : public ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler
{
    ULONG m_ref = 1;
    std::shared_ptr<CaptionScriptRegistration> m_reg;
    ICoreWebView2* m_core;

public:
    CaptionScriptAddedHandler(std::shared_ptr<CaptionScriptRegistration> reg, ICoreWebView2* core)
        : m_reg(std::move(reg)), m_core(core) { m_core->AddRef(); }
    virtual ~CaptionScriptAddedHandler() { m_core->Release(); }

    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, LPCWSTR id) override
    {
        if (FAILED(errorCode) || !id) return S_OK;

        // Removal was requested before the id was known: remove it now.
        if (m_reg->removed) m_core->RemoveScriptToExecuteOnDocumentCreated(id);
        else m_reg->id = id;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler)
        {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG count = --m_ref;
        if (count == 0) delete this;
        return count;
    }
};


// -------- Caption overlay (native input side) ---------------------------------------------------


#define CAPTION_OVERLAY_ID 50

/// State of the caption overlay: an invisible child window placed above the WebView2 window
/// that captures input for the caption buttons. Its window region is the buttons rect, so the
/// rest of the page is untouched. The top resize edge is handled by a separate strip window.
struct CaptionOverlay
{
    HWND hwnd = nullptr;
    HWND parent = nullptr;
    HWND strip = nullptr; /// Top resize strip (see ResizeStripProc).
    WebviewWindow* win = nullptr;

    LRESULT hover = HTNOWHERE;   /// Button under the pointer (HTMINBUTTON/HTMAXBUTTON/HTCLOSE).
    LRESULT pressed = HTNOWHERE; /// Button being pressed (mouse captured).
    bool trackingLeave = false;
    bool active = true;
    bool maximized = false;

    std::string lastPushedState;
    std::shared_ptr<CaptionScriptRegistration> script;
};

static CaptionOverlay* getCaptionOverlay(HWND parentHwnd)
{
    if (!parentHwnd) return nullptr;
    HWND overlay = GetDlgItem(parentHwnd, CAPTION_OVERLAY_ID);
    if (!overlay) return nullptr;
    return reinterpret_cast<CaptionOverlay*>(GetWindowLongPtrW(overlay, GWLP_USERDATA));
}

static bool isCaptionButton(LRESULT ht)
{
    return ht == HTMINBUTTON || ht == HTMAXBUTTON || ht == HTCLOSE;
}

static bool isTopResizeCode(LRESULT ht)
{
    return ht == HTTOP || ht == HTTOPLEFT || ht == HTTOPRIGHT;
}

static const char* captionButtonName(LRESULT ht)
{
    switch (ht)
    {
        case HTMINBUTTON: return "min";
        case HTMAXBUTTON: return "max";
        case HTCLOSE:     return "close";
        default:          return "";
    }
}

/// Serializes the state consumed by CAPTION_WIDGET_SCRIPT.
static std::string captionStateJson(CaptionOverlay* o)
{
    const CaptionMetrics m = captionMetrics(o->parent);
    const LONG_PTR style = GetWindowLongPtrW(o->parent, GWL_STYLE);

    std::string json = "{";
    json += "\"w\":" + std::to_string(m.btnW);
    json += ",\"h\":" + std::to_string(m.btnH);
    json += ",\"dpi\":" + std::to_string(m.dpi);
    json += std::string(",\"hover\":\"") + captionButtonName(o->hover) + "\"";
    json += std::string(",\"pressed\":\"") + captionButtonName(o->pressed) + "\"";
    json += std::string(",\"max\":") + (o->maximized ? "true" : "false");
    json += std::string(",\"active\":") + (o->active ? "true" : "false");
    json += std::string(",\"minOn\":") + ((style & WS_MINIMIZEBOX) ? "true" : "false");
    json += std::string(",\"maxOn\":") + ((style & WS_MAXIMIZEBOX) ? "true" : "false");
    json += "}";
    return json;
}

/// Returns the CoreWebView2 of the window (AddRef'd), or nullptr.
static ICoreWebView2* captionCoreWebView(CaptionOverlay* o)
{
    if (!o->win || !o->win->m_windowHandle.controller) return nullptr;
    ICoreWebView2* core = nullptr;
    o->win->m_windowHandle.controller->get_CoreWebView2(&core);
    return core;
}

/// Sends the current state to the page, skipping redundant updates.
static void pushCaptionState(CaptionOverlay* o, bool force = false)
{
    std::string json = captionStateJson(o);
    if (!force && json == o->lastPushedState) return;
    o->lastPushedState = json;
    if (o->win) o->win->eval("window.__wvCaption && window.__wvCaption.set(" + json + ");");
}

static void unregisterCaptionScript(CaptionOverlay* o)
{
    if (!o->script) return;
    o->script->removed = true;
    if (!o->script->id.empty())
    {
        if (ICoreWebView2* core = captionCoreWebView(o))
        {
            core->RemoveScriptToExecuteOnDocumentCreated(o->script->id.c_str());
            core->Release();
        }
    }
    o->script.reset();
}

/// (Re)registers the widget script for future documents, with the current state baked in, and
/// runs it on the current document.
static void registerCaptionScript(CaptionOverlay* o)
{
    unregisterCaptionScript(o);

    ICoreWebView2* core = captionCoreWebView(o);
    if (!core) return;

    const std::string json = captionStateJson(o);
    const std::string script = std::string(CAPTION_WIDGET_SCRIPT) + "(" + json + ");";
    const std::wstring wscript(script.begin(), script.end()); // Script is pure ASCII

    o->script = std::make_shared<CaptionScriptRegistration>();
    auto* handler = new CaptionScriptAddedHandler(o->script, core);
    core->AddScriptToExecuteOnDocumentCreated(wscript.c_str(), handler);
    handler->Release();

    core->ExecuteScript(wscript.c_str(), nullptr);
    core->Release();

    o->lastPushedState = json;
}

/// Hit-tests a point (screen coordinates) against the overlay's interactive areas.
static LRESULT captionHitTest(CaptionOverlay* o, POINT screenPt)
{
    POINT pt = screenPt;
    ScreenToClient(o->hwnd, &pt);

    RECT rc;
    GetClientRect(o->hwnd, &rc);
    const int width = rc.right;
    const CaptionMetrics m = captionMetrics(o->parent);

    const int buttonsLeft = width - 3 * m.btnW;
    if (pt.y >= 0 && pt.y < m.btnH && pt.x >= buttonsLeft && pt.x < width)
    {
        switch ((pt.x - buttonsLeft) / m.btnW)
        {
            case 0:  return HTMINBUTTON;
            case 1:  return HTMAXBUTTON;
            default: return HTCLOSE;
        }
    }

    return HTNOWHERE;
}

/// Positions the overlay over the top of the client area and updates its window region.
static void layoutCaptionOverlay(CaptionOverlay* o)
{
    if (!o || IsIconic(o->parent)) return;

    RECT rc;
    GetClientRect(o->parent, &rc);
    const int width = rc.right - rc.left;
    const CaptionMetrics m = captionMetrics(o->parent);

    SetWindowPos(o->hwnd, HWND_TOP, 0, 0, width, m.btnH, SWP_NOACTIVATE | SWP_SHOWWINDOW);

    HRGN region = CreateRectRgn(width - 3 * m.btnW, 0, width, m.btnH);
    SetWindowRgn(o->hwnd, region, TRUE); // The system owns the region from now on

    // WebView2's host window is created with WS_CLIPSIBLINGS, which makes it cut a hole where
    // the overlay is (showing the backdrop instead of the page). The overlay draws nothing, so
    // let the content render below it.
    for (HWND child = GetWindow(o->parent, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
    {
        if (child == o->hwnd) continue;
        LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
        if (style & WS_CLIPSIBLINGS)
        {
            SetWindowLongPtrW(child, GWL_STYLE, style & ~WS_CLIPSIBLINGS);
            SetWindowPos(child, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }
}

// -------- Top resize strip ----------------------------------------------------------------------


/// Window procedure of the top resize strip: an invisible popup owned by the window, straddling
/// its top edge (half outside, half inside), like the invisible resize borders of native windows.
/// A child window can't extend outside its parent, hence a separate top-level window.
static LRESULT CALLBACK ResizeStripProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    HWND owner = GetWindow(hwnd, GW_OWNER);

    switch (msg)
    {
        case WM_NCHITTEST:
        {
            if (!owner) break;
            const POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            const RECT vr = visibleFrame(owner);
            const CaptionMetrics m = captionMetrics(owner);

            // Diagonal from the outer end of the strip up to m.corner past the visible corner,
            // matching the side borders below (see StyleSubclassProc).
            if (pt.x < vr.left + m.corner) return HTTOPLEFT;
            if (pt.x >= vr.right - m.corner) return HTTOPRIGHT;
            return HTTOP;
        }

        // The strip itself never takes activation: the owner is activated instead.
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        // Let the owner run the system resize loop (or vertical maximize on double click).
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK:
            if (owner && isTopResizeCode(static_cast<LRESULT>(wParam)))
            {
                SetForegroundWindow(owner);
                SendMessageW(owner, msg, wParam, lParam);
                return 0;
            }
            break;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT:
            ValidateRect(hwnd, nullptr);
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/// Places the resize strip centered on the owner's top edge, or hides it when the window
/// can't be resized from there (maximized, minimized, hidden or not resizable).
static void layoutResizeStrip(CaptionOverlay* o)
{
    if (!o || !o->strip) return;

    const bool usable = IsWindowVisible(o->parent) && !IsIconic(o->parent) && !IsZoomed(o->parent)
        && isResizableWindow(o->parent);
    if (!usable)
    {
        ShowWindow(o->strip, SW_HIDE);
        return;
    }

    RECT wr;
    GetWindowRect(o->parent, &wr);
    const CaptionMetrics m = captionMetrics(o->parent);

    // The window rect includes the invisible side borders, so the strip spans them too.
    SetWindowPos(o->strip, nullptr, wr.left, wr.top - m.resize / 2, wr.right - wr.left, m.resize,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}


// -------- Caption overlay window procedure ------------------------------------------------------


static void setCaptionHover(CaptionOverlay* o, LRESULT ht)
{
    o->hover = isCaptionButton(ht) ? ht : HTNOWHERE;
    pushCaptionState(o);
}

/// Executes the action of a caption button through WM_SYSCOMMAND, so the system animations
/// and the usual message flow (e.g. WM_CLOSE) are preserved.
static void executeCaptionButton(CaptionOverlay* o, LRESULT ht)
{
    const LONG_PTR style = GetWindowLongPtrW(o->parent, GWL_STYLE);
    switch (ht)
    {
        case HTMINBUTTON:
            if (style & WS_MINIMIZEBOX) PostMessageW(o->parent, WM_SYSCOMMAND, SC_MINIMIZE, 0);
            break;
        case HTMAXBUTTON:
            if (style & WS_MAXIMIZEBOX)
                PostMessageW(o->parent, WM_SYSCOMMAND, IsZoomed(o->parent) ? SC_RESTORE : SC_MAXIMIZE, 0);
            break;
        case HTCLOSE:
            PostMessageW(o->parent, WM_SYSCOMMAND, SC_CLOSE, 0);
            break;
    }
}

/// Window procedure of the caption overlay.
static LRESULT CALLBACK CaptionOverlayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* o = reinterpret_cast<CaptionOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        o = reinterpret_cast<CaptionOverlay*>(cs->lpCreateParams);
        o->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(o));
    }

    if (!o) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg)
    {
        // Report caption-button codes. Returning HTMAXBUTTON also enables
        // the Snap Layouts flyout on Windows 11.
        case WM_NCHITTEST:
            return captionHitTest(o, { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });

        case WM_NCMOUSEMOVE:
        {
            if (!o->trackingLeave)
            {
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0 };
                o->trackingLeave = TrackMouseEvent(&tme) != FALSE;
            }
            setCaptionHover(o, static_cast<LRESULT>(wParam));
            return 0;
        }

        case WM_NCMOUSELEAVE:
            o->trackingLeave = false;
            if (o->pressed == HTNOWHERE) setCaptionHover(o, HTNOWHERE);
            return 0;

        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK:
        {
            const LRESULT ht = static_cast<LRESULT>(wParam);

            // Never let DefWindowProc handle caption buttons: it would draw classic ones.
            if (isCaptionButton(ht))
            {
                o->pressed = ht;
                o->hover = ht;
                SetCapture(hwnd);
                pushCaptionState(o);
            }
            return 0;
        }

        case WM_NCLBUTTONUP:
            return 0;

        // While a button is pressed, the mouse is captured and messages arrive as client ones.
        case WM_MOUSEMOVE:
        {
            if (o->pressed == HTNOWHERE) break;
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);
            o->hover = captionHitTest(o, pt) == o->pressed ? o->pressed : HTNOWHERE;
            pushCaptionState(o);
            return 0;
        }

        case WM_LBUTTONUP:
        {
            if (o->pressed == HTNOWHERE) break;
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);
            const LRESULT pressed = o->pressed;
            const bool released = captionHitTest(o, pt) == pressed;
            ReleaseCapture(); // Clears the pressed state through WM_CAPTURECHANGED
            if (released) executeCaptionButton(o, pressed);
            return 0;
        }

        case WM_CAPTURECHANGED:
        {
            if (o->pressed == HTNOWHERE) break;
            o->pressed = HTNOWHERE;
            POINT pt;
            GetCursorPos(&pt);
            setCaptionHover(o, captionHitTest(o, pt));
            return 0;
        }

        // Right click on the buttons area: show the window menu, like a native caption.
        case WM_NCRBUTTONUP:
        {
            if (!isCaptionButton(static_cast<LRESULT>(wParam))) break;
            SendMessageW(o->parent, 0x0313 /* WM_POPUPSYSTEMMENU */, 0, lParam);
            return 0;
        }

        // Nothing is drawn: buttons are rendered by the web content.
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT:
            ValidateRect(hwnd, nullptr);
            return 0;

        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            delete o;
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/// Creates the caption overlay for the given window and registers the buttons widget.
/// Does nothing if it already exists.
static void createCaptionOverlay(HWND parentHwnd, WebviewWindow* win)
{
    if (!parentHwnd || getCaptionOverlay(parentHwnd)) return;

    static bool registered = false;
    if (!registered)
    {
        WNDCLASSW wc = { };
        wc.lpfnWndProc = CaptionOverlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.lpszClassName = L"WebviewCaptionOverlay";
        registered = RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;

        wc.lpfnWndProc = ResizeStripProc;
        wc.lpszClassName = L"WebviewResizeStrip";
        registered = (RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) && registered;
    }

    auto* o = new CaptionOverlay();
    o->parent = parentHwnd;
    o->win = win;
    o->maximized = IsZoomed(parentHwnd) != FALSE;
    o->active = GetActiveWindow() == parentHwnd;

    // WS_EX_NOREDIRECTIONBITMAP: the window has no surface at all, so it is fully see-through
    // while still receiving input.
    HWND hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP,
        L"WebviewCaptionOverlay",
        nullptr,
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 0, 0,
        parentHwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(CAPTION_OVERLAY_ID)),
        GetModuleHandleW(nullptr),
        o
    );

    if (!hwnd)
    {
        delete o;
        return;
    }

    // Owned popup: always right above the window in z-order, hidden from the taskbar/Alt+Tab,
    // and destroyed with it. No surface, so it is invisible while still receiving input.
    o->strip = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
        L"WebviewResizeStrip",
        nullptr,
        WS_POPUP,
        0, 0, 0, 0,
        parentHwnd,
        nullptr,
        GetModuleHandleW(nullptr),
        nullptr
    );

    layoutCaptionOverlay(o);
    layoutResizeStrip(o);
    registerCaptionScript(o);
}

/// Destroys the caption overlay of the given window, if any, and removes the buttons widget.
static void removeCaptionOverlay(HWND parentHwnd)
{
    CaptionOverlay* o = getCaptionOverlay(parentHwnd);
    if (!o) return;

    unregisterCaptionScript(o);
    if (o->win) o->win->eval("window.__wvCaption && window.__wvCaption.remove();");
    if (o->strip) DestroyWindow(o->strip);
    DestroyWindow(o->hwnd); // Deletes o
}


// -------- Subclass procedures -------------------------------------------------------------------


/// Subclass procedure for style-related adjustements.
LRESULT CALLBACK StyleSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /* dwRefData */)
{
    switch (msg)
    {
        // Calc size for non-client area to adjust the window's client area, taking the titlebar space to make it disappear
        case WM_NCCALCSIZE:
        {
            NCCALCSIZE_PARAMS* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            const int originalTop = params->rgrc[0].top;

            LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (ret != 0) return ret;

            if (IsZoomed(hwnd))
            {
                HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
                MONITORINFO mi = {};
                mi.cbSize = sizeof(mi);
                GetMonitorInfo(hmon, &mi);
                params->rgrc[0].top = mi.rcWork.top;
            }
            else
            {
                params->rgrc[0].top = originalTop;
            }
            return 0;
        }

        // The invisible side borders are non-client area of this window. Since the top border
        // was removed, their upper part must report the diagonal resize codes explicitly, down
        // to m.corner below the visible corner (same reach as the strip's corner zones).
        case WM_NCHITTEST:
        {
            LRESULT ht = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (IsZoomed(hwnd) || !isResizableWindow(hwnd)) return ht;
            if (ht != HTLEFT && ht != HTRIGHT && ht != HTTOPLEFT && ht != HTTOPRIGHT && ht != HTTOP) return ht;

            const POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            const RECT vr = visibleFrame(hwnd);
            const CaptionMetrics m = captionMetrics(hwnd);

            const bool left = pt.x < (vr.left + vr.right) / 2;
            if (pt.y < vr.top + m.corner) return left ? HTTOPLEFT : HTTOPRIGHT;
            return left ? HTLEFT : HTRIGHT;
        }

        // Keep the resize strip glued to the top edge (moves, resizes, show/hide).
        case WM_WINDOWPOSCHANGED:
        {
            LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);
            layoutResizeStrip(getCaptionOverlay(hwnd));
            return ret;
        }

        // Keep the caption overlay above the content and in sync with the window state.
        case WM_SIZE:
        {
            CaptionOverlay* o = getCaptionOverlay(hwnd);
            if (!o || wParam == SIZE_MINIMIZED) break;

            layoutCaptionOverlay(o);
            const bool maximized = wParam == SIZE_MAXIMIZED;
            if (maximized != o->maximized)
            {
                o->maximized = maximized;
                registerCaptionScript(o); // Future documents start with the right glyph
            }
            pushCaptionState(o);
            break;
        }

        case WM_STYLECHANGED:
        case WM_DPICHANGED:
        {
            LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (CaptionOverlay* o = getCaptionOverlay(hwnd))
            {
                layoutCaptionOverlay(o);
                layoutResizeStrip(o);
                pushCaptionState(o);
            }
            return ret;
        }

        case WM_ACTIVATE:
        {
            if (CaptionOverlay* o = getCaptionOverlay(hwnd))
            {
                o->active = LOWORD(wParam) != WA_INACTIVE;
                pushCaptionState(o);
            }
            break;
        }

        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, StyleSubclassProc, uIdSubclass);
            break;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}


// -------- WebviewWindow Implementation ----------------------------------------------------------


void WebviewWindow::setBackdrop(WindowBackdropEffect backdrop)
{
    MARGINS margins = { -1, -1, -1, -1 };
    DwmExtendFrameIntoClientArea(m_windowHandle.hwnd, &margins);

    DWORD attr;
    switch (backdrop)
    {
        case WindowBackdropEffect::Solid:
            attr = DWMSBT_MAINWINDOW;
            break;
        case WindowBackdropEffect::Vibrant:
            attr = DWMSBT_TRANSIENTWINDOW;
            break;
        case WindowBackdropEffect::Transparent:
            attr = DWMSBT_NONE;
            break;

        default:
            break;
    }

    DwmSetWindowAttribute(m_windowHandle.hwnd, static_cast<DWMWINDOWATTRIBUTE>(DWMWA_SYSTEMBACKDROP_TYPE), &attr, sizeof(backdrop));
    SetWindowPos(m_windowHandle.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    RedrawWindow(m_windowHandle.hwnd, nullptr, nullptr, RDW_UPDATENOW | RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);

}

void WebviewWindow::setFrame(WindowFrameStyle frameStyle)
{
    LONG_PTR style = GetWindowLongPtr(m_windowHandle.hwnd, GWL_STYLE);

    switch (frameStyle)
    {
        case WindowFrameStyle::All:
            style |= WS_THICKFRAME | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
            removeCaptionOverlay(m_windowHandle.hwnd);
            RemoveWindowSubclass(m_windowHandle.hwnd, StyleSubclassProc, WINDOW_STYLE_PROC_ID);
            break;

        case WindowFrameStyle::NoTitlebar:
            style |= WS_THICKFRAME | WS_CAPTION | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
            style &= ~WS_SYSMENU;
            SetWindowSubclass(m_windowHandle.hwnd, StyleSubclassProc, WINDOW_STYLE_PROC_ID, 0);
            break;

        case WindowFrameStyle::None:
            style &= ~(WS_THICKFRAME | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
            removeCaptionOverlay(m_windowHandle.hwnd);
            RemoveWindowSubclass(m_windowHandle.hwnd, StyleSubclassProc, WINDOW_STYLE_PROC_ID);
            break;

        default:
            break;
    }

    SetWindowLongPtr(m_windowHandle.hwnd, GWL_STYLE, style);
    SetWindowPos(m_windowHandle.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);

    // Created after the frame change so its layout uses the final client area.
    if (frameStyle == WindowFrameStyle::NoTitlebar)
        createCaptionOverlay(m_windowHandle.hwnd, this);

    RedrawWindow(m_windowHandle.hwnd, nullptr, nullptr, RDW_UPDATENOW | RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

#endif // _WIN32
