#include "taskbar_tap_ipc.h"
#include "srw_lock.h"
#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <ocidl.h>
#include <xamlom.h>
#include <roapi.h>
#include <winstring.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <windows.foundation.h>
#include <windows.foundation.numerics.h>
#include <windows.graphics.effects.h>
#include <windows.graphics.effects.interop.h>
#include <windows.ui.h>
#include <windows.ui.composition.h>
#include <windows.ui.xaml.h>
#include <windows.ui.xaml.hosting.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <windows.ui.xaml.media.h>
#include <windows.ui.xaml.shapes.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace WUX  = ABI::Windows::UI::Xaml;
namespace WUXH = ABI::Windows::UI::Xaml::Hosting;
namespace WUXM = ABI::Windows::UI::Xaml::Media;
namespace WUXS = ABI::Windows::UI::Xaml::Shapes;
namespace WUC  = ABI::Windows::UI::Composition;
namespace WGE  = ABI::Windows::Graphics::Effects;
namespace WF   = ABI::Windows::Foundation;
namespace WFN  = ABI::Windows::Foundation::Numerics;

namespace {

HINSTANCE g_hInst = nullptr;
std::atomic<LONG> g_moduleRefs{ 0 };
std::atomic<bool> g_initStarted{ false };
// Site currently owning the XAML diagnostics subscription, or 0. A token instead of a bool so a
// late release from a previous site can never clear the claim a newer site has taken over.
std::atomic<uintptr_t> g_siteOwner{ 0 };
std::atomic<bool> g_siteReady{ false };
std::atomic<bool> g_readyEventSignaled{ false };
std::atomic<uint64_t> g_selfTapHash{ 0 };
leapaper::SrwLock g_readyEvtMtx;
HANDLE g_readyEvtHandle = nullptr;
wchar_t g_dispatchWndClass[64]{};

static uint64_t GetSelfTapHash() {
    uint64_t h = g_selfTapHash.load(std::memory_order_acquire);
    if (h != 0) return h;
    wchar_t selfPath[1024]{};
    DWORD len = GetModuleFileNameW(g_hInst, selfPath, ARRAYSIZE(selfPath));
    if (len > 0 && len < ARRAYSIZE(selfPath)) {
        // A transient open/read failure (indexer, AV scanner, a delete-on-close writer) must not
        // pin the module-base fallback below as this build's identity for the rest of the session:
        // the watcher compares that value against the host's expectedTapHash and would retire a
        // perfectly healthy build, restoring the stock taskbar until Explorer restarts.
        for (int attempt = 0; attempt < 3 && h == 0; ++attempt) {
            h = leapaper::ComputeFileFnv64(selfPath);
            if (h == 0 && attempt < 2) Sleep(10);
        }
    }
    if (h == 0) h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_hInst)) | 1ULL;
    g_selfTapHash.store(h, std::memory_order_release);
    return h;
}

constexpr UINT kMsgApplyTapState   = WM_APP + 0x21;
constexpr UINT kMsgDestroyDispatch = WM_APP + 0x22;
constexpr UINT kMsgDrainDrops      = WM_APP + 0x23;

// Bounded self-retry for an apply that collided with a writer publishing a new configuration
// (shared state "busy"). The timer id encodes the retry index, so no per-thread state is needed,
// at most one timer is armed per window, and the whole range is killed with the window.
constexpr UINT_PTR kApplyRetryTimerFirst = 0x7A70;
constexpr UINT_PTR kApplyRetryTimerLast  = 0x7A73; // exclusive: at most 3 retries
constexpr UINT kApplyRetryDelayMs = 20u;

// Entries whose apply path has been short-circuited are probed for liveness at most once per
// interval per UI thread (see ProbeStaleEntries).
constexpr uint64_t kEntryLivenessSweepMs = 30000ull;

std::atomic<int> g_inFlightDiagAttempts{ 0 };

constexpr WPARAM kApplyNormal        = 0;
constexpr WPARAM kApplyRestore       = 1;
constexpr WPARAM kApplyRestoreAndAck = 2;
constexpr WPARAM kApplyDestroyOnly   = 3;

using PFN_InitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

// Zero-allocation WinRT fast-pass HSTRING reference (for string literals / long-lived buffers).
class HStringRef {
public:
    explicit HStringRef(const wchar_t* s) {
        if (s) WindowsCreateStringReference(s, static_cast<UINT32>(wcslen(s)), &_hdr, &_h);
    }
    HStringRef(const HStringRef&) = delete;
    HStringRef& operator=(const HStringRef&) = delete;
    HSTRING Get() const { return _h; }
private:
    HSTRING_HEADER _hdr{};
    HSTRING _h = nullptr;
};

static bool IsDeadObjectHr(HRESULT hr) {
    return hr == RO_E_CLOSED ||
           hr == RPC_E_DISCONNECTED ||
           hr == HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE) ||
           hr == E_HANDLE;
}

// Compact contiguous map for tiny Explorer collections (1-8 monitors/threads): avoids hash-table
// heap buckets inside explorer.exe and eliminates std::_Hash template bloat from the TAP DLL.
template <typename K, typename V>
class SmallMap {
public:
    using Storage = std::vector<std::pair<K, V>>;
    using mapped_type = V;
    using iterator = typename Storage::iterator;

    iterator begin() { return _items.begin(); }
    iterator end() { return _items.end(); }
    size_t size() const { return _items.size(); }
    bool empty() const { return _items.empty(); }
    void clear() { _items.clear(); }

    iterator find(const K& key) {
        for (auto it = _items.begin(); it != _items.end(); ++it) {
            if (it->first == key) return it;
        }
        return _items.end();
    }
    V& operator[](const K& key) {
        if (auto it = find(key); it != _items.end()) return it->second;
        _items.emplace_back(key, V{});
        return _items.back().second;
    }
    iterator erase(iterator it) { return _items.erase(it); }

private:
    Storage _items;
};

template <typename T>
static void CloseAndResetComPtr(ComPtr<T>& ptr) {
    if (!ptr) return;
    ComPtr<WF::IClosable> closable;
    if (SUCCEEDED(ptr.As(&closable)) && closable) {
        closable->Close();
    }
    ptr.Reset();
}

// Per-STA-thread cached WinRT activation factories (released on the same UI thread in CleanupThreadEntriesOnUiThread)
struct UiThreadFactories {
    ComPtr<WUXM::IVisualTreeHelperStatics> vth;
    ComPtr<WUXH::IElementCompositionPreviewStatics> preview;
    ComPtr<WUXM::ISolidColorBrushFactory> solidBrushFactory;
    ComPtr<WF::IPropertyValueStatics> propVal;
    ComPtr<WUC::ICompositionEffectSourceParameterFactory> paramFactory;
    ComPtr<WUXS::IShapeStatics> shapeStatics;
    ComPtr<WUX::IFrameworkElementStatics2> feStatics2;
    ComPtr<WUX::IUIElementStatics> uiStatics;
    ComPtr<WUX::IDependencyProperty> opacityProp;
    ComPtr<WUX::IDependencyProperty> visibilityProp;
    ComPtr<WUX::IDependencyProperty> requestedThemeProp;
    ComPtr<WUX::IDependencyProperty> fillProp;
    ComPtr<IInspectable> unsetValue;
    ComPtr<WUXM::IBrush> transparentBrush;

    WUXM::IVisualTreeHelperStatics* GetVth() {
        if (!vth) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_Media_VisualTreeHelper);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&vth));
        }
        return vth.Get();
    }
    WUXH::IElementCompositionPreviewStatics* GetPreview() {
        if (!preview) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_Hosting_ElementCompositionPreview);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&preview));
        }
        return preview.Get();
    }
    WUXM::ISolidColorBrushFactory* GetSolidBrushFactory() {
        if (!solidBrushFactory) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_Media_SolidColorBrush);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&solidBrushFactory));
        }
        return solidBrushFactory.Get();
    }
    WF::IPropertyValueStatics* GetPropVal() {
        if (!propVal) {
            HStringRef cls(RuntimeClass_Windows_Foundation_PropertyValue);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&propVal));
        }
        return propVal.Get();
    }
    WUC::ICompositionEffectSourceParameterFactory* GetParamFactory() {
        if (!paramFactory) {
            HStringRef cls(RuntimeClass_Windows_UI_Composition_CompositionEffectSourceParameter);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&paramFactory));
        }
        return paramFactory.Get();
    }
    WUXS::IShapeStatics* GetShapeStatics() {
        if (!shapeStatics) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_Shapes_Shape);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&shapeStatics));
        }
        return shapeStatics.Get();
    }
    WUX::IFrameworkElementStatics2* GetFeStatics2() {
        if (!feStatics2) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_FrameworkElement);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&feStatics2));
        }
        return feStatics2.Get();
    }
    WUX::IUIElementStatics* GetUiStatics() {
        if (!uiStatics) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_UIElement);
            RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&uiStatics));
        }
        return uiStatics.Get();
    }
    WUX::IDependencyProperty* GetOpacityProp() {
        if (!opacityProp) {
            if (auto* statics = GetUiStatics()) statics->get_OpacityProperty(&opacityProp);
        }
        return opacityProp.Get();
    }
    WUX::IDependencyProperty* GetVisibilityProp() {
        if (!visibilityProp) {
            if (auto* statics = GetUiStatics()) statics->get_VisibilityProperty(&visibilityProp);
        }
        return visibilityProp.Get();
    }
    WUX::IDependencyProperty* GetRequestedThemeProp() {
        if (!requestedThemeProp) {
            if (auto* statics = GetFeStatics2()) statics->get_RequestedThemeProperty(&requestedThemeProp);
        }
        return requestedThemeProp.Get();
    }
    WUX::IDependencyProperty* GetFillProp() {
        if (!fillProp) {
            if (auto* statics = GetShapeStatics()) statics->get_FillProperty(&fillProp);
        }
        return fillProp.Get();
    }
    IInspectable* GetUnsetValue() {
        if (!unsetValue) {
            HStringRef cls(RuntimeClass_Windows_UI_Xaml_DependencyProperty);
            ComPtr<WUX::IDependencyPropertyStatics> statics;
            if (SUCCEEDED(RoGetActivationFactory(cls.Get(), IID_PPV_ARGS(&statics)))) {
                statics->get_UnsetValue(&unsetValue);
            }
        }
        return unsetValue.Get();
    }
    WUXM::IBrush* GetTransparentBrush() {
        if (!transparentBrush) {
            if (auto* factory = GetSolidBrushFactory()) {
                ABI::Windows::UI::Color clearCol{ 0, 0, 0, 0 };
                ComPtr<WUXM::ISolidColorBrush> solid;
                if (SUCCEEDED(factory->CreateInstanceWithColor(clearCol, &solid)) && solid) {
                    solid.As(&transparentBrush);
                }
            }
        }
        return transparentBrush.Get();
    }
};

static void ResolveIslandTargets(HWND islandHwnd, uint64_t& outTaskbarHwnd, uint64_t& outMonitorId) {
    outTaskbarHwnd = 0;
    outMonitorId = 0;
    if (!islandHwnd || !IsWindow(islandHwnd)) return;
    HWND rootBar = GetAncestor(islandHwnd, GA_ROOT);
    if (!rootBar) rootBar = islandHwnd;
    outTaskbarHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rootBar));
    HMONITOR mon = MonitorFromWindow(rootBar, MONITOR_DEFAULTTONEAREST);
    outMonitorId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon));
}

// True only when the island's root window is known and is not a taskbar. The IPC contract
// already defines a taskbar island's root (ResolveIslandTargets) as the exact Shell_TrayWnd /
// Shell_SecondaryTrayWnd HWND; an island without a resolvable window keeps the old behaviour.
static bool IsKnownNonTaskbarIsland(HWND islandHwnd) {
    if (!islandHwnd || !IsWindow(islandHwnd)) return false;
    HWND root = GetAncestor(islandHwnd, GA_ROOT);
    if (!root) root = islandHwnd;
    wchar_t cls[64]{};
    if (GetClassNameW(root, cls, ARRAYSIZE(cls)) <= 0) return false;
    return wcscmp(cls, L"Shell_TrayWnd") != 0 && wcscmp(cls, L"Shell_SecondaryTrayWnd") != 0;
}

static void ResolveMonitorAppearance(
    const leapaper::TapSharedState& st,
    uint64_t taskbarHwnd,
    uint64_t monitorId,
    uint32_t& outStyle,
    uint32_t& outShowBorder) {
    outStyle = st.style;
    outShowBorder = st.showBorder;
    if (!st.enabled || st.restoreAll || st.hostExiting) {
        outStyle = leapaper::TAP_STYLE_NORMAL;
        outShowBorder = 1;
        return;
    }
    if (st.monitorCount > 0) {
        const uint32_t count = (st.monitorCount <= leapaper::kMaxTapMonitors)
            ? st.monitorCount
            : leapaper::kMaxTapMonitors;
        if (taskbarHwnd != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                if (st.monitors[i].taskbarHwnd == taskbarHwnd) {
                    outStyle = st.monitors[i].style;
                    outShowBorder = st.monitors[i].showBorder;
                    return;
                }
            }
        }
        if (monitorId != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                if (st.monitors[i].monitorId == monitorId) {
                    outStyle = st.monitors[i].style;
                    outShowBorder = st.monitors[i].showBorder;
                    return;
                }
            }
        }
    }
}

// Minimal D2D GaussianBlur/Acrylic effect node (mirrors TranslucentTB's XamlBlurBrush: ICompositor2::CreateBackdropBrush).
// Uses fixed inline slots (max 3 props / 2 sources) to avoid per-node vector heap allocations inside explorer.exe.
class BlurEffectNode final
    : public WGE::IGraphicsEffect
    , public WGE::IGraphicsEffectSource
    , public WGE::IGraphicsEffectD2D1Interop {
public:
    explicit BlurEffectNode(const GUID& effectId) : _effectId(effectId) {}

    void AddProperty(ComPtr<WF::IPropertyValue> val) {
        if (_propCount < ARRAYSIZE(_props)) _props[_propCount++] = std::move(val);
    }
    void AddSource(ComPtr<WGE::IGraphicsEffectSource> src) {
        if (_sourceCount < ARRAYSIZE(_sources)) _sources[_sourceCount++] = std::move(src);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IInspectable || riid == __uuidof(WGE::IGraphicsEffect)) {
            *ppv = static_cast<WGE::IGraphicsEffect*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(WGE::IGraphicsEffectSource)) {
            *ppv = static_cast<WGE::IGraphicsEffectSource*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(WGE::IGraphicsEffectD2D1Interop)) {
            *ppv = static_cast<WGE::IGraphicsEffectD2D1Interop*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++_refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --_refs;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE GetIids(ULONG* iidCount, IID** iids) override {
        if (iidCount) *iidCount = 0;
        if (iids) *iids = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* className) override {
        if (className) *className = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* trustLevel) override {
        if (trustLevel) *trustLevel = BaseTrust;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Name(HSTRING* name) override {
        if (!name) return E_POINTER;
        *name = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Name(HSTRING) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetEffectId(GUID* id) override {
        if (!id) return E_POINTER;
        *id = _effectId;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNamedPropertyMapping(
        LPCWSTR, UINT*, WGE::GRAPHICS_EFFECT_PROPERTY_MAPPING*) override {
        return E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyCount(UINT* count) override {
        if (!count) return E_POINTER;
        *count = _propCount;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(UINT index, WF::IPropertyValue** value) override {
        if (!value) return E_POINTER;
        if (index >= _propCount || !_props[index]) {
            *value = nullptr;
            return E_BOUNDS;
        }
        *value = _props[index].Get();
        (*value)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSource(UINT index, WGE::IGraphicsEffectSource** source) override {
        if (!source) return E_POINTER;
        if (index >= _sourceCount || !_sources[index]) {
            *source = nullptr;
            return E_BOUNDS;
        }
        *source = _sources[index].Get();
        (*source)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSourceCount(UINT* count) override {
        if (!count) return E_POINTER;
        *count = _sourceCount;
        return S_OK;
    }

private:
    std::atomic<ULONG> _refs{ 1 };
    GUID _effectId{};
    ComPtr<WF::IPropertyValue> _props[3];
    ComPtr<WGE::IGraphicsEffectSource> _sources[2];
    UINT _propCount = 0;
    UINT _sourceCount = 0;
};

static ComPtr<WF::IPropertyValue> MakeFloatProp(WF::IPropertyValueStatics* pv, float v) {
    ComPtr<IInspectable> box;
    if (!pv || FAILED(pv->CreateSingle(v, &box)) || !box) return nullptr;
    ComPtr<WF::IPropertyValue> out;
    box.As(&out);
    return out;
}

static ComPtr<WF::IPropertyValue> MakeUInt32Prop(WF::IPropertyValueStatics* pv, UINT32 v) {
    ComPtr<IInspectable> box;
    if (!pv || FAILED(pv->CreateUInt32(v, &box)) || !box) return nullptr;
    ComPtr<WF::IPropertyValue> out;
    box.As(&out);
    return out;
}

static ComPtr<WF::IPropertyValue> MakeColor4Prop(WF::IPropertyValueStatics* pv, float r, float g, float b, float a) {
    float rgba[4] = { r, g, b, a };
    ComPtr<IInspectable> box;
    if (!pv || FAILED(pv->CreateSingleArray(4, rgba, &box)) || !box) return nullptr;
    ComPtr<WF::IPropertyValue> out;
    box.As(&out);
    return out;
}

static ComPtr<WUC::ICompositor> GetCompositorForElement(WUX::IUIElement* ui, UiThreadFactories& factories) {
    if (!ui) return nullptr;
    auto* preview = factories.GetPreview();
    if (!preview) return nullptr;
    ComPtr<WUC::IVisual> elemVisual;
    if (FAILED(preview->GetElementVisual(ui, &elemVisual)) || !elemVisual) return nullptr;
    ComPtr<WUC::ICompositionObject> compObj;
    if (FAILED(elemVisual.As(&compObj)) || !compObj) return nullptr;
    ComPtr<WUC::ICompositor> compositor;
    compObj->get_Compositor(&compositor);
    return compositor;
}

static HRESULT SetElementChildBackdropVisual(WUX::IUIElement* ui, WUC::IVisual* visual, UiThreadFactories* factories = nullptr) {
    if (!ui) return E_INVALIDARG;
    if (factories) {
        auto* preview = factories->GetPreview();
        if (!preview) return E_FAIL;
        return preview->SetElementChildVisual(ui, visual);
    }
    HStringRef previewCls(RuntimeClass_Windows_UI_Xaml_Hosting_ElementCompositionPreview);
    ComPtr<WUXH::IElementCompositionPreviewStatics> preview;
    HRESULT hr = RoGetActivationFactory(previewCls.Get(), IID_PPV_ARGS(&preview));
    if (FAILED(hr) || !preview) return FAILED(hr) ? hr : E_FAIL;
    return preview->SetElementChildVisual(ui, visual);
}

static ComPtr<WUC::ICompositionEffectFactory> CreateBackdropEffectFactory(
    WUC::ICompositor* compositor,
    bool isAcrylic,
    bool darkFrost,
    UiThreadFactories& factories) {
    if (!compositor) return nullptr;
    auto* pv = factories.GetPropVal();
    auto* paramFactory = factories.GetParamFactory();
    if (!pv || !paramFactory) return nullptr;

    HStringRef paramName(L"backdrop");
    ComPtr<WUC::ICompositionEffectSourceParameter> srcParam;
    if (FAILED(paramFactory->Create(paramName.Get(), &srcParam)) || !srcParam) return nullptr;
    ComPtr<WGE::IGraphicsEffectSource> backdropSource;
    if (FAILED(srcParam.As(&backdropSource)) || !backdropSource) return nullptr;

    // Distinct visual pipelines over ICompositor2::CreateBackdropBrush():
    // - Blur:    5.0px pure optical glass blur (zero tint overlay, crystal-clear wallpaper color passthrough)
    // - Acrylic: 30.0px deep diffusion composited in-shader (CLSID_D2D1Flood + CLSID_D2D1Composite SOURCE_OVER)
    const float blurRadius = isAcrylic ? 30.0f : 5.0f;
    const UINT32 optMode   = isAcrylic ? D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED : D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED;
    // nothrow: an allocation failure must surface as "no effect" instead of a C++ exception
    // unwinding through Explorer's XAML/COM frames (std::terminate inside explorer.exe).
    ComPtr<BlurEffectNode> blurNode;
    blurNode.Attach(new (std::nothrow) BlurEffectNode(CLSID_D2D1GaussianBlur));
    if (!blurNode) return nullptr;
    blurNode->AddProperty(MakeFloatProp(pv, blurRadius));
    blurNode->AddProperty(MakeUInt32Prop(pv, optMode));
    blurNode->AddProperty(MakeUInt32Prop(pv, D2D1_BORDER_MODE_HARD));
    blurNode->AddSource(backdropSource);

    if (!isAcrylic) {
        ComPtr<WGE::IGraphicsEffect> rootEffect;
        blurNode.As(&rootEffect);
        ComPtr<WUC::ICompositionEffectFactory> effectFactory;
        if (FAILED(compositor->CreateEffectFactory(rootEffect.Get(), &effectFactory)) || !effectFactory) return nullptr;
        return effectFactory;
    }

    ComPtr<WGE::IGraphicsEffectSource> blurSrc;
    blurNode.As(&blurSrc);

    ComPtr<BlurEffectNode> floodNode;
    floodNode.Attach(new (std::nothrow) BlurEffectNode(CLSID_D2D1Flood));
    if (!floodNode) return nullptr;
    // CLSID_D2D1Flood forwards raw channels into D2D1_COMPOSITE_MODE_SOURCE_OVER, which expects premultiplied RGBA.
    if (darkFrost) {
        constexpr float a = 0.40f;
        floodNode->AddProperty(MakeColor4Prop(pv, (20.0f / 255.0f) * a, (24.0f / 255.0f) * a, (32.0f / 255.0f) * a, a));
    } else {
        constexpr float a = 0.44f;
        floodNode->AddProperty(MakeColor4Prop(pv, (242.0f / 255.0f) * a, (245.0f / 255.0f) * a, (252.0f / 255.0f) * a, a));
    }
    ComPtr<WGE::IGraphicsEffectSource> floodSrc;
    floodNode.As(&floodSrc);

    ComPtr<BlurEffectNode> compFloodNode;
    compFloodNode.Attach(new (std::nothrow) BlurEffectNode(CLSID_D2D1Composite));
    if (!compFloodNode) return nullptr;
    compFloodNode->AddProperty(MakeUInt32Prop(pv, D2D1_COMPOSITE_MODE_SOURCE_OVER));
    compFloodNode->AddSource(blurSrc);
    compFloodNode->AddSource(floodSrc);

    ComPtr<WGE::IGraphicsEffect> floodRoot;
    compFloodNode.As(&floodRoot);
    ComPtr<WUC::ICompositionEffectFactory> floodFactory;
    if (SUCCEEDED(compositor->CreateEffectFactory(floodRoot.Get(), &floodFactory)) && floodFactory) {
        return floodFactory;
    }

    ComPtr<WGE::IGraphicsEffect> blurOnlyRoot;
    blurNode.As(&blurOnlyRoot);
    ComPtr<WUC::ICompositionEffectFactory> blurOnlyFactory;
    compositor->CreateEffectFactory(blurOnlyRoot.Get(), &blurOnlyFactory);
    return blurOnlyFactory;
}

static ComPtr<WUC::ICompositionBrush> CreateFreshBlurBrush(
    WUC::ICompositor* compositor,
    WUC::ICompositionEffectFactory* factory,
    ComPtr<WUC::ICompositionBackdropBrush>* outBackdrop = nullptr) {
    if (!compositor || !factory) return nullptr;
    // CRITICAL (TranslucentTB XamlBlurBrush.cpp): Explorer's XAML taskbar island MUST use
    // ICompositor2::CreateBackdropBrush() (NOT CreateHostBackdropBrush, which samples black in XAML Islands).
    ComPtr<WUC::ICompositor2> comp2;
    if (FAILED(compositor->QueryInterface(IID_PPV_ARGS(&comp2))) || !comp2) return nullptr;
    ComPtr<WUC::ICompositionBackdropBrush> bd;
    if (FAILED(comp2->CreateBackdropBrush(&bd)) || !bd) return nullptr;

    ComPtr<WUC::ICompositionBrush> bdBrush;
    if (FAILED(bd.As(&bdBrush)) || !bdBrush) {
        CloseAndResetComPtr(bd);
        return nullptr;
    }

    ComPtr<WUC::ICompositionEffectBrush> effectBrush;
    if (FAILED(factory->CreateBrush(&effectBrush)) || !effectBrush) {
        CloseAndResetComPtr(bd);
        return nullptr;
    }
    HStringRef paramName(L"backdrop");
    if (FAILED(effectBrush->SetSourceParameter(paramName.Get(), bdBrush.Get()))) {
        CloseAndResetComPtr(effectBrush);
        CloseAndResetComPtr(bd);
        return nullptr;
    }
    if (outBackdrop) *outBackdrop = bd;

    ComPtr<WUC::ICompositionBrush> outBrush;
    effectBrush.As(&outBrush);
    return outBrush;
}

class LeapaperTapSite final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    LeapaperTapSite() { ++g_moduleRefs; }
    ~LeapaperTapSite() {
        ResetReadyEventForSite();
        StopWatcher();
        CloseSharedState();
        ReleaseSiteClaim();
        --g_moduleRefs;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IObjectWithSite) {
            *ppv = static_cast<IObjectWithSite*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IVisualTreeServiceCallback) || riid == __uuidof(IVisualTreeServiceCallback2)) {
            *ppv = static_cast<IVisualTreeServiceCallback2*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++_refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --_refs;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        try {
            return SetSiteImpl(pUnkSite);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    void DetachSite(bool unadvise, bool stopWatcher) {
        _detaching.store(true, std::memory_order_release);
        ResetReadyEventForSite();
        if (stopWatcher) {
            StopWatcher();
        }
        CloseSharedState();
        // Each per-thread window restores the overrides it applied in its kMsgDestroyDispatch
        // handler, on the thread that owns those XAML elements. The site claim is what
        // serialises "the old site has finished restoring" against "the next site captures the
        // original values", and OriginalProperty::Capture stores whatever local value it finds,
        // so dropping the claim here while those restores are still queued would let a
        // successor site capture our overrides as the original values — the taskbar would then
        // stay transparent (or keep the wrong theme) until Explorer restarts.
        // Every posted window therefore acks by releasing the claim itself once its restore is
        // done (see WM_NCDESTROY); with no window left there is nothing to wait for. The
        // destructor releases the claim as a backstop when a window never acked (thread already
        // gone), which is also the only case where the claim can outlive this call.
        BeginUiWindowTeardown();
        ComPtr<IVisualTreeService3> vtsToUnadvise;
        ComPtr<IXamlDiagnostics> diagToRelease;
        ComPtr<IUnknown> siteToRelease;
        {
            leapaper::SrwLockGuard lock(_mtx);
            _handleToKey.clear();
            _sourceIslandHwnds.clear();
            _hasPendingSourceIslands.store(false, std::memory_order_release);
            vtsToUnadvise = std::move(_vts);
            diagToRelease = std::move(_xamlDiag);
            siteToRelease = std::move(_site);
        }
        if (unadvise && vtsToUnadvise) {
            vtsToUnadvise->UnadviseVisualTreeChange(this);
        }
        diagToRelease.Reset();
        siteToRelease.Reset();
        bool releaseClaimNow = false;
        bool signalRetireNow = false;
        {
            leapaper::SrwLockGuard lock(_mtx);
            _siteDetached = true;
            if (!_retireInProgress && _pendingCleanupWindows.empty()) {
                releaseClaimNow = true;
                if (_signalRetireRestored && !_retireSignaled) {
                    _retireSignaled = true;
                    signalRetireNow = true;
                }
            }
        }
        if (signalRetireNow) SignalRestoredEvent();
        // ReleaseSiteClaim() also clears g_initStarted once g_siteOwner drops to 0.
        if (releaseClaimNow) ReleaseSiteClaim();
    }

    HRESULT SetSiteImpl(IUnknown* pUnkSite) {
        if (!pUnkSite) {
            if (_detaching.exchange(true, std::memory_order_acq_rel)) return S_OK;
            DetachSite(/*unadvise=*/true, /*stopWatcher=*/true);
            return S_OK;
        }

        // Enforce a single active site per DLL in Explorer so two watchers/snapshots can never
        // race over the same XAML elements or capture each other's overrides as "original".
        // The claim is released by this site only, possibly from a UI thread after SetSite(nullptr)
        // (see the kMsgDestroyDispatch handler), hence the owner token.
        uintptr_t expectedOwner = 0;
        if (!g_siteOwner.compare_exchange_strong(expectedOwner, reinterpret_cast<uintptr_t>(this),
                                                 std::memory_order_acq_rel)) {
            return E_FAIL;
        }
        {
            leapaper::SrwLockGuard lock(_mtx);
            _siteDetached = false;
            _siteRetired = false;
            _retireInProgress = false;
            _signalRetireRestored = false;
            _retireSignaled = false;
            _site = pUnkSite;
        }
        _detaching.store(false, std::memory_order_release);
        _retired.store(false, std::memory_order_release);
        _ownsSiteClaim = true;

        // _xamlDiag is read by OnVisualTreeChange on every XAML UI thread, so it is published and
        // retired under _mtx like _vts (a callback on another taskbar thread must never observe a
        // ComPtr that SetSite is resetting at the same time).
        ComPtr<IXamlDiagnostics> localDiag;
        pUnkSite->QueryInterface(IID_PPV_ARGS(&localDiag));
        ComPtr<IVisualTreeService3> localVts;
        bool advised = false;
        if (SUCCEEDED(pUnkSite->QueryInterface(IID_PPV_ARGS(&localVts))) && localVts) {
            if (!localDiag) localVts.As(&localDiag);
        }
        {
            leapaper::SrwLockGuard lock(_mtx);
            _xamlDiag = localDiag;
            _vts = localVts;
        }
        if (localVts) {
            advised = SUCCEEDED(localVts->AdviseVisualTreeChange(this));
        }

        if (!advised || !localDiag || !StartWatcher()) {
            // AdviseVisualTreeChange starts replaying the live tree right away, so dispatch windows
            // and registered entries (with kMsgApplyTapState already queued) can exist by now. Tear
            // them down exactly like SetSite(nullptr) does: block further applies, let each window
            // clean up on its own thread, and keep the claim until they have acked.
            DetachSite(/*unadvise=*/advised, /*stopWatcher=*/false);
            return E_FAIL;
        }
        MarkSiteReady();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) return E_POINTER;
        ComPtr<IUnknown> site;
        {
            leapaper::SrwLockGuard lock(_mtx);
            site = _site;
        }
        if (!site) {
            *ppvSite = nullptr;
            return E_FAIL;
        }
        return site->QueryInterface(riid, ppvSite);
    }

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation relation,
        VisualElement element,
        VisualMutationType mutationType) override {
        try {
            return OnVisualTreeChangeImpl(relation, element, mutationType);
        } catch (...) {
            return S_OK;
        }
    }

    HRESULT OnVisualTreeChangeImpl(
        ParentChildRelation relation,
        VisualElement element,
        VisualMutationType mutationType) {
        if (_retired.load(std::memory_order_acquire) || _detaching.load(std::memory_order_acquire)) return S_OK;
        if (mutationType == Remove) {
            const DWORD curTid = GetCurrentThreadId();
            std::vector<HWND> notifyDropHwnds;
            // Entries owned by this thread that has no dispatch window would be queued in
            // _pendingDrops with nothing able to post the drain message, and would stay pinned for
            // the rest of the session. Restore those in place, after _mtx is released.
            PendingDrops localDrops{};
            {
                leapaper::SrwLockGuard lock(_mtx);
                if (auto sit = _sourceIslandHwnds.find(element.Handle); sit != _sourceIslandHwnds.end()) {
                    _sourceIslandHwnds.erase(sit);
                    _hasPendingSourceIslands.store(!_sourceIslandHwnds.empty(), std::memory_order_release);
                }
                auto hasDrainTarget = [&](DWORD ownerTid) {
                    auto uit = _uiWindows.find(ownerTid);
                    return uit != _uiWindows.end() && uit->second && IsWindow(uit->second);
                };
                auto queueNotify = [&](DWORD ownerTid) {
                    auto uit = _uiWindows.find(ownerTid);
                    if (uit != _uiWindows.end() && uit->second && IsWindow(uit->second) &&
                        std::find(notifyDropHwnds.begin(), notifyDropHwnds.end(), uit->second) == notifyDropHwnds.end()) {
                        notifyDropHwnds.push_back(uit->second);
                    }
                };
                auto dropFillEntry = [&](std::shared_ptr<FillEntry>&& entry) {
                    if (!entry) return;
                    const DWORD ownerTid = entry->uiThreadId ? entry->uiThreadId : curTid;
                    if (ownerTid == curTid && !hasDrainTarget(ownerTid)) {
                        localDrops.fills.push_back(std::move(entry));
                        return;
                    }
                    _pendingDrops[ownerTid].fills.push_back(std::move(entry));
                    queueNotify(ownerTid);
                };
                auto dropStrokeEntry = [&](std::shared_ptr<StrokeEntry>&& entry) {
                    if (!entry) return;
                    const DWORD ownerTid = entry->uiThreadId ? entry->uiThreadId : curTid;
                    if (ownerTid == curTid && !hasDrainTarget(ownerTid)) {
                        localDrops.strokes.push_back(std::move(entry));
                        return;
                    }
                    _pendingDrops[ownerTid].strokes.push_back(std::move(entry));
                    queueNotify(ownerTid);
                };
                auto dropRootEntry = [&](std::shared_ptr<ThemeRootEntry>&& entry) {
                    if (!entry) return;
                    const DWORD ownerTid = entry->uiThreadId ? entry->uiThreadId : curTid;
                    if (ownerTid == curTid && !hasDrainTarget(ownerTid)) {
                        localDrops.roots.push_back(std::move(entry));
                        return;
                    }
                    _pendingDrops[ownerTid].roots.push_back(std::move(entry));
                    queueNotify(ownerTid);
                };
                auto it = _handleToKey.find(element.Handle);
                if (it != _handleToKey.end()) {
                    const InstanceHandle targetKey = it->second;
                    bool removedRoot = false;
                    if (auto f = _fills.find(targetKey); f != _fills.end()) {
                        dropFillEntry(std::move(f->second));
                        _fills.erase(f);
                    }
                    if (auto s = _strokes.find(targetKey); s != _strokes.end()) {
                        dropStrokeEntry(std::move(s->second));
                        _strokes.erase(s);
                    }
                    if (auto r = _themeRoots.find(targetKey); r != _themeRoots.end()) {
                        removedRoot = true;
                        dropRootEntry(std::move(r->second));
                        _themeRoots.erase(r);
                    }
                    if (removedRoot) {
                        for (auto fit = _fills.begin(); fit != _fills.end(); ) {
                            if (fit->second && fit->second->themeRootKey == targetKey) {
                                dropFillEntry(std::move(fit->second));
                                fit = _fills.erase(fit);
                            } else {
                                ++fit;
                            }
                        }
                        for (auto sit = _strokes.begin(); sit != _strokes.end(); ) {
                            if (sit->second && sit->second->themeRootKey == targetKey) {
                                dropStrokeEntry(std::move(sit->second));
                                sit = _strokes.erase(sit);
                            } else {
                                ++sit;
                            }
                        }
                    }
                    PruneOrphanedHandleMappingsLocked(targetKey);
                }
            }
            if (!localDrops.fills.empty() || !localDrops.strokes.empty() || !localDrops.roots.empty()) {
                // Same work the kMsgDrainDrops handler would have done on this thread; no factories
                // are needed because an entry on a thread without a dispatch window was never
                // applied (every apply is driven by a window message/timer), so its OriginalProperty
                // snapshots are empty and only the ComPtrs are released here.
                RestoreDroppedEntries(localDrops, nullptr);
            }
            for (HWND h : notifyDropHwnds) {
                PostMessageW(h, kMsgDrainDrops, 0, 0);
            }
            return S_OK;
        }

        if (mutationType != Add) return S_OK;

        HWND pendingIslandHwnd = nullptr;
        if (relation.Parent != 0 && _hasPendingSourceIslands.load(std::memory_order_acquire)) {
            leapaper::SrwLockGuard lock(_mtx);
            if (auto it = _sourceIslandHwnds.find(relation.Parent); it != _sourceIslandHwnds.end()) {
                pendingIslandHwnd = it->second;
                _sourceIslandHwnds.erase(it);
                _hasPendingSourceIslands.store(!_sourceIslandHwnds.empty(), std::memory_order_release);
            }
        }

        const bool interestingName = element.Name &&
            (wcscmp(element.Name, L"BackgroundFill") == 0 ||
             wcscmp(element.Name, L"BackgroundStroke") == 0);
        const bool interestingType = !element.Type ||
            wcsstr(element.Type, L"DesktopWindowXamlSource") != nullptr ||
            wcsstr(element.Type, L"TaskbarBackground") != nullptr;
        if (!pendingIslandHwnd && !interestingName && !interestingType) return S_OK;

        ComPtr<IXamlDiagnostics> xamlDiag;
        {
            leapaper::SrwLockGuard lock(_mtx);
            xamlDiag = _xamlDiag;
        }
        if (!xamlDiag) return S_OK;

        ComPtr<IInspectable> insp;
        if (FAILED(xamlDiag->GetIInspectableFromHandle(element.Handle, &insp)) || !insp) return S_OK;

        ComPtr<WUXH::IDesktopWindowXamlSource> xamlSource;
        if (SUCCEEDED(insp.As(&xamlSource)) && xamlSource) {
            HWND islandHwnd = nullptr;
            ComPtr<IDesktopWindowXamlSourceNative> nativeSource;
            if (SUCCEEDED(xamlSource.As(&nativeSource)) && nativeSource) {
                nativeSource->get_WindowHandle(&islandHwnd);
            }
            // Explorer hosts other system XAML islands on Windows.UI.Xaml besides the taskbar. Their
            // content must not become a theme root (the icon style would force RequestedTheme on
            // them and the entry would pin their tree), nor be walked on every (re)creation.
            if (IsKnownNonTaskbarIsland(islandHwnd)) return S_OK;
            auto factories = GetUiFactoriesForCurrentThread();
            auto* vth = factories ? factories->GetVth() : nullptr;
            uint64_t tbHwnd = 0;
            uint64_t monId = 0;
            ResolveIslandTargets(islandHwnd, tbHwnd, monId);
            ComPtr<WUX::IUIElement> content;
            if (SUCCEEDED(xamlSource->get_Content(&content)) && content) {
                ComPtr<WUX::IDependencyObject> rootDep;
                if (SUCCEEDED(content.As(&rootDep)) && rootDep) {
                    RegisterThemeRoot(rootDep.Get(), element.Handle, islandHwnd, tbHwnd, monId, false);
                    WalkSubtree(rootDep.Get(), vth, 0, tbHwnd, monId);
                    if (HWND uiHwnd = EnsureUiWindowForCurrentThread()) {
                        PostApplyNormalCoalesced(GetCurrentThreadId(), uiHwnd);
                    }
                }
            } else if (islandHwnd) {
                // Content has not been assigned yet (put_Content arrives later): remember the
                // island HWND keyed by the XamlSource handle so the first attached content root
                // still resolves its taskbar HWND / HMONITOR on multi-monitor setups.
                leapaper::SrwLockGuard lock(_mtx);
                if (!_detaching.load(std::memory_order_acquire) && !_retired.load(std::memory_order_acquire)) {
                    _sourceIslandHwnds[element.Handle] = islandHwnd;
                    _hasPendingSourceIslands.store(true, std::memory_order_release);
                }
            }
            return S_OK;
        }

        ComPtr<WUX::IDependencyObject> depObj;
        if (SUCCEEDED(insp.As(&depObj)) && depObj) {
            auto factories = GetUiFactoriesForCurrentThread();
            auto* vth = factories ? factories->GetVth() : nullptr;
            if (pendingIslandHwnd) {
                uint64_t tbHwnd = 0;
                uint64_t monId = 0;
                ResolveIslandTargets(pendingIslandHwnd, tbHwnd, monId);
                RegisterThemeRoot(depObj.Get(), element.Handle, pendingIslandHwnd, tbHwnd, monId, false);
                WalkSubtree(depObj.Get(), vth, 0, tbHwnd, monId);
                if (HWND uiHwnd = EnsureUiWindowForCurrentThread()) {
                    PostApplyNormalCoalesced(GetCurrentThreadId(), uiHwnd);
                }
                return S_OK;
            }
            const bool isContainer = element.Type &&
                wcsstr(element.Type, L"TaskbarBackground") != nullptr;
            if (isContainer) {
                WalkSubtree(depObj.Get(), vth, 0, 0, 0);
                if (HWND uiHwnd = EnsureUiWindowForCurrentThread()) {
                    PostApplyNormalCoalesced(GetCurrentThreadId(), uiHwnd);
                }
            } else {
                TryRegisterElement(depObj.Get(), element.Handle, vth, 0, 0, true);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) override {
        return S_OK;
    }

    void ApplyCurrentOnUiThread(DWORD tid, WPARAM mode, int retryAttempt = 0) {
        // A detaching or retired site only restores (its windows are already being torn down and
        // restore everything in kMsgDestroyDispatch / kApplyDestroyOnly). A kApplyNormal or
        // busy-retry timer still queued ahead of that teardown would otherwise re-apply overrides
        // a moment before they are restored, i.e. needless XAML writes into a tree being detached.
        if (mode == kApplyNormal) {
            // Clear coalescing latch BEFORE reading shared state so any update arriving after this
            // point queues one fresh apply pass.
            {
                leapaper::SrwLockGuard lock(_mtx);
                if (auto it = _applyPending.find(tid); it != _applyPending.end()) it->second = false;
            }
            if (_detaching.load(std::memory_order_acquire) || _retired.load(std::memory_order_acquire)) {
                return;
            }
        }
        leapaper::TapSharedState st{};
        const auto state = mode == kApplyNormal ? ReadSharedStateEx(st) : ReadResult::Unavailable;
        // A writer still publishing a new configuration is not a restore request. Nothing was
        // applied here, and the watcher marks a generation as applied as soon as the message was
        // posted, so re-post this apply on a short timer instead of dropping the update.
        if (state == ReadResult::Busy) {
            ScheduleApplyRetry(tid, retryAttempt);
            return;
        }
        // 0 means "unknown build" in the shared header (see the watcher's identical guard below);
        // treating it as a mismatch here would silently ignore every update from such a host.
        if (state == ReadResult::Ok && st.expectedTapHash != 0 && st.expectedTapHash != GetSelfTapHash()) return;
        const bool isRestore = (state != ReadResult::Ok || st.restoreAll || st.hostExiting || !st.enabled);
        if (isRestore) {
            st.enabled = 0;
            st.iconStyle = leapaper::TAP_ICON_AUTO;
            st.style = leapaper::TAP_STYLE_NORMAL;
            st.showBorder = 1;
            st.restoreAll = 1;
        }

        std::vector<std::shared_ptr<FillEntry>> fillsRef;
        std::vector<std::shared_ptr<StrokeEntry>> strokesRef;
        std::vector<std::shared_ptr<ThemeRootEntry>> rootsRef;
        const uint64_t nowTick = GetTickCount64();
        bool runLivenessSweep = false;
        {
            leapaper::SrwLockGuard lock(_mtx);
            fillsRef.reserve(_fills.size());
            for (const auto& [h, entry] : _fills) {
                if (entry && entry->uiThreadId == tid) fillsRef.push_back(entry);
            }
            strokesRef.reserve(_strokes.size());
            for (const auto& [h, entry] : _strokes) {
                if (entry && entry->uiThreadId == tid) strokesRef.push_back(entry);
            }
            rootsRef.reserve(_themeRoots.size());
            for (const auto& [h, entry] : _themeRoots) {
                if (entry && entry->uiThreadId == tid) rootsRef.push_back(entry);
            }
            // Dead entries are otherwise invisible: the steady-state early-return paths above never
            // touch the XAML object, so only an explicit probe can notice a closed element.
            uint64_t& lastSweep = _lastLivenessSweepTick[tid];
            runLivenessSweep = (nowTick - lastSweep >= kEntryLivenessSweepMs);
            if (runLivenessSweep) lastSweep = nowTick;
        }

        DrainPendingDropsOnUiThread(tid);
        auto factories = GetUiFactoriesForCurrentThread();
        if (!factories) return;

        for (const auto& entry : rootsRef) {
            if (entry->islandHwnd && (st.forceNonce != entry->lastForceNonce || entry->monitorId == 0 || entry->taskbarHwnd == 0)) {
                uint64_t refreshedTb = 0;
                uint64_t refreshedMon = 0;
                ResolveIslandTargets(entry->islandHwnd, refreshedTb, refreshedMon);
                if (refreshedTb != 0) entry->taskbarHwnd = refreshedTb;
                if (refreshedMon != 0) entry->monitorId = refreshedMon;
            }
        }
        auto syncTargetIds = [&](auto& entry) {
            if (entry->themeRootKey != 0) {
                for (const auto& root : rootsRef) {
                    if (root->key == entry->themeRootKey) {
                        if (root->taskbarHwnd != 0) entry->taskbarHwnd = root->taskbarHwnd;
                        if (root->monitorId != 0) entry->monitorId = root->monitorId;
                        break;
                    }
                }
            }
        };

        std::vector<InstanceHandle> themeChangedRoots;
        auto hasThemeChangedRoot = [&](InstanceHandle key) {
            return key != 0 && std::find(themeChangedRoots.begin(), themeChangedRoots.end(), key) != themeChangedRoots.end();
        };
        std::vector<InstanceHandle> deadRoots;
        std::vector<InstanceHandle> deadFills;
        std::vector<InstanceHandle> deadStrokes;

        if (isRestore) {
            // Restore Fill and Stroke before restoring RequestedTheme so XAML's own theme
            // propagation immediately refreshes the restored brushes to the live Windows theme.
            for (const auto& entry : fillsRef) {
                syncTargetIds(entry);
                if (!ApplyFillOnUiThread(*entry, st, *factories, true)) {
                    deadFills.push_back(entry->key);
                }
            }
            for (const auto& entry : strokesRef) {
                syncTargetIds(entry);
                if (!ApplyStrokeOnUiThread(*entry, st, *factories, true)) {
                    deadStrokes.push_back(entry->key);
                }
            }
            for (const auto& entry : rootsRef) {
                bool themeChanged = false;
                if (!ApplyThemeRootOnUiThread(*entry, st, *factories, themeChanged)) {
                    deadRoots.push_back(entry->key);
                }
            }
        } else {
            for (const auto& entry : rootsRef) {
                bool themeChanged = false;
                if (!ApplyThemeRootOnUiThread(*entry, st, *factories, themeChanged)) {
                    deadRoots.push_back(entry->key);
                } else if (themeChanged && !hasThemeChangedRoot(entry->key)) {
                    themeChangedRoots.push_back(entry->key);
                }
            }
            for (const auto& entry : fillsRef) {
                syncTargetIds(entry);
                const bool rootThemeChanged = hasThemeChangedRoot(entry->themeRootKey);
                if (!ApplyFillOnUiThread(*entry, st, *factories, rootThemeChanged)) {
                    deadFills.push_back(entry->key);
                }
            }
            for (const auto& entry : strokesRef) {
                syncTargetIds(entry);
                const bool rootThemeChanged = hasThemeChangedRoot(entry->themeRootKey);
                if (!ApplyStrokeOnUiThread(*entry, st, *factories, rootThemeChanged)) {
                    deadStrokes.push_back(entry->key);
                }
            }
        }

        std::vector<std::shared_ptr<ThemeRootEntry>> droppedDeadRoots;
        std::vector<std::shared_ptr<FillEntry>> droppedDeadFills;
        std::vector<std::shared_ptr<StrokeEntry>> droppedDeadStrokes;
        if (runLivenessSweep && !isRestore) {
            ProbeStaleEntries(fillsRef, strokesRef, nowTick, deadFills, deadStrokes);
        }
        if (!deadRoots.empty() || !deadFills.empty() || !deadStrokes.empty()) {
            leapaper::SrwLockGuard lock(_mtx);
            for (InstanceHandle k : deadRoots) {
                if (auto it = _themeRoots.find(k); it != _themeRoots.end()) {
                    droppedDeadRoots.push_back(std::move(it->second));
                    _themeRoots.erase(it);
                }
            }
            for (InstanceHandle k : deadFills) {
                if (auto it = _fills.find(k); it != _fills.end()) {
                    droppedDeadFills.push_back(std::move(it->second));
                    _fills.erase(it);
                }
            }
            for (InstanceHandle k : deadStrokes) {
                if (auto it = _strokes.find(k); it != _strokes.end()) {
                    droppedDeadStrokes.push_back(std::move(it->second));
                    _strokes.erase(it);
                }
            }
            PruneOrphanedHandleMappingsLocked();
        }
        for (auto& f : droppedDeadFills) {
            if (f) ResetFillResources(*f, factories.get(), true, false);
        }
    }

    static void SignalReadyEventLocked() {
        if (!g_readyEvtHandle) {
            wchar_t evtName[128]{};
            leapaper::FormatTapReadyEventName(GetSelfTapHash(), GetCurrentProcessId(), evtName, 128);
            g_readyEvtHandle = CreateEventW(nullptr, TRUE, TRUE, evtName);
            if (!g_readyEvtHandle && GetLastError() == ERROR_ACCESS_DENIED) {
                g_readyEvtHandle = OpenEventW(EVENT_MODIFY_STATE, FALSE, evtName);
            }
        }
        if (g_readyEvtHandle) {
            SetEvent(g_readyEvtHandle);
            g_readyEventSignaled.store(true, std::memory_order_release);
        }
    }

    static void ResetReadyEventLocked() {
        g_readyEventSignaled.store(false, std::memory_order_release);
        if (g_readyEvtHandle) {
            ResetEvent(g_readyEvtHandle);
            CloseHandle(g_readyEvtHandle);
            g_readyEvtHandle = nullptr;
        } else {
            wchar_t evtName[128]{};
            leapaper::FormatTapReadyEventName(GetSelfTapHash(), GetCurrentProcessId(), evtName, 128);
            if (HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, evtName)) {
                ResetEvent(ready);
                CloseHandle(ready);
            }
        }
    }

    static void SignalReadyEvent() {
        leapaper::SrwLockGuard lock(g_readyEvtMtx);
        // Re-check under the ready-event lock so a concurrent SetSite(nullptr) or retire cannot
        // have its ResetReadyEventForSite() undone by an in-flight hook callback.
        if (!g_siteReady.load(std::memory_order_acquire) || g_siteOwner.load(std::memory_order_acquire) == 0) {
            return;
        }
        SignalReadyEventLocked();
    }

    void MarkSiteReady() {
        leapaper::SrwLockGuard lock(g_readyEvtMtx);
        if (_detaching.load(std::memory_order_acquire) || _retired.load(std::memory_order_acquire) ||
            g_siteOwner.load(std::memory_order_acquire) != reinterpret_cast<uintptr_t>(this)) {
            return;
        }
        g_siteReady.store(true, std::memory_order_release);
        SignalReadyEventLocked();
    }

    void ResetReadyEventForSite() {
        leapaper::SrwLockGuard lock(g_readyEvtMtx);
        if (g_siteOwner.load(std::memory_order_acquire) != reinterpret_cast<uintptr_t>(this)) {
            return;
        }
        g_siteReady.store(false, std::memory_order_release);
        ResetReadyEventLocked();
    }

    static void SignalRestoredEvent(uint64_t session = 0) {
        wchar_t name[96]{};
        if (session) leapaper::FormatTapSessionRestoredEventName(session, name, ARRAYSIZE(name));
        if (HANDLE restored = OpenEventW(EVENT_MODIFY_STATE, FALSE, session ? name : leapaper::kTapRestoredEvtName)) {
            SetEvent(restored);
            CloseHandle(restored);
        }
    }

private:
    // Save the original local value, including whether it came from the XAML
    // style. Setting every property to a hard-coded default loses Explorer's own
    // theme resources (and can leave the taskbar transparent after disabling).
    struct OriginalProperty {
        ComPtr<WUX::IDependencyObject> object;
        ComPtr<WUX::IDependencyProperty> property;
        ComPtr<IInspectable> local;
        bool unset = false;
        bool changed = false;

        template <typename T>
        HRESULT Capture(T* target, WUX::IDependencyProperty* key, UiThreadFactories& factories) {
            if (changed) return S_OK;
            auto* marker = factories.GetUnsetValue();
            if (!target || !key || !marker) return E_FAIL;
            ComPtr<WUX::IDependencyObject> dep;
            HRESULT hr = target->QueryInterface(IID_PPV_ARGS(&dep));
            if (FAILED(hr) || !dep) return FAILED(hr) ? hr : E_FAIL;
            ComPtr<IInspectable> value;
            hr = dep->ReadLocalValue(key, &value);
            if (FAILED(hr)) return hr;
            ComPtr<IUnknown> valueId, unsetId;
            if (value) value.As(&valueId);
            marker->QueryInterface(IID_PPV_ARGS(&unsetId));
            object = dep;
            property = key;
            unset = valueId && valueId.Get() == unsetId.Get();
            local = unset ? nullptr : value;
            return S_OK;
        }

        HRESULT Restore() {
            if (!changed) return S_OK;
            // Move the snapshot out before setting XAML properties, since doing
            // so can synchronously trigger a visual tree notification.
            auto old = std::move(*this);
            *this = {};
            if (!old.object || !old.property) return S_OK;
            const HRESULT hr = old.unset ? old.object->ClearValue(old.property.Get())
                : old.object->SetValue(old.property.Get(), old.local.Get());
            if (FAILED(hr) && !IsDeadObjectHr(hr) && !changed) *this = std::move(old);
            return hr;
        }

        // Forget the saved value without writing it back to XAML. Only used while the owning
        // window is torn down from the outside: the element belongs to a visual tree that is
        // already going away, so the write is pointless and the call itself is the risk.
        void DropSnapshot() { *this = {}; }
    };

    struct FillEntry {
        InstanceHandle key = 0;
        InstanceHandle themeRootKey = 0;
        uint64_t taskbarHwnd = 0;
        uint64_t monitorId = 0;
        ComPtr<WUX::IUIElement> fillUi;
        ComPtr<WUXS::IShape> fillShape;
        OriginalProperty originalFill;
        OriginalProperty originalVisibility;
        OriginalProperty originalOpacity;
        bool spriteAttached = false;
        ComPtr<WUC::ICompositor> compositor;
        ComPtr<WUC::ISpriteVisual> sprite;
        ComPtr<WUC::IVisual> spriteVisual;
        ComPtr<WUC::ICompositionBrush> activeEffectBrush;
        ComPtr<WUC::ICompositionBackdropBrush> activeBackdropBrush;
        ComPtr<WUC::ICompositionEffectFactory> cachedBlurFactory;
        ComPtr<WUC::ICompositionEffectFactory> cachedDarkAcrylicFactory;
        ComPtr<WUC::ICompositionEffectFactory> cachedLightAcrylicFactory;
        DWORD uiThreadId = 0;
        uint32_t lastAppliedStyle = UINT32_MAX;
        uint32_t lastForceNonce = 0;
        uint64_t lastSeenTick = 0; // GetTickCount64() of the last touch/liveness probe
        int lastDarkFrost = -1;
    };

    struct StrokeEntry {
        InstanceHandle key = 0;
        InstanceHandle themeRootKey = 0;
        uint64_t taskbarHwnd = 0;
        uint64_t monitorId = 0;
        ComPtr<WUX::IUIElement> ui;
        OriginalProperty originalOpacity;
        DWORD uiThreadId = 0;
        int lastWantShow = -1;
        uint32_t lastForceNonce = 0;
        uint64_t lastSeenTick = 0; // GetTickCount64() of the last touch/liveness probe
    };

    struct ThemeRootEntry {
        InstanceHandle key = 0;
        HWND islandHwnd = nullptr;
        uint64_t taskbarHwnd = 0;
        uint64_t monitorId = 0;
        ComPtr<WUX::IFrameworkElement2> fe2;
        ComPtr<WUX::IDependencyObject> depObj;
        DWORD uiThreadId = 0;
        int lastAppliedIconStyle = -1;
        OriginalProperty originalTheme;
        uint32_t lastForceNonce = 0;
    };

    struct PendingDrops {
        std::vector<std::shared_ptr<FillEntry>> fills;
        std::vector<std::shared_ptr<StrokeEntry>> strokes;
        std::vector<std::shared_ptr<ThemeRootEntry>> roots;
    };

    std::shared_ptr<UiThreadFactories> GetUiFactoriesForCurrentThread() {
        const DWORD tid = GetCurrentThreadId();
        leapaper::SrwLockGuard lock(_mtx);
        if (auto it = _uiFactories.find(tid); it != _uiFactories.end() && it->second) {
            return it->second;
        }
        auto created = std::make_shared<UiThreadFactories>();
        // Only cache STA-affine WinRT factories for threads with a tracked dispatch window whose
        // WM_NCDESTROY / CleanupThreadEntriesOnUiThread guarantees same-thread release. Probes on
        // unrelated Explorer XAML threads get a temporary instance released before returning.
        if (_uiWindows.find(tid) != _uiWindows.end()) {
            _uiFactories[tid] = created;
        }
        return created;
    }

    void PruneOrphanedHandleMappingsLocked(InstanceHandle forceEraseKey = 0) {
        for (auto it = _handleToKey.begin(); it != _handleToKey.end(); ) {
            const InstanceHandle k = it->second;
            if ((forceEraseKey != 0 && k == forceEraseKey) ||
                (_fills.find(k) == _fills.end() &&
                 _strokes.find(k) == _strokes.end() &&
                 _themeRoots.find(k) == _themeRoots.end())) {
                it = _handleToKey.erase(it);
            } else {
                ++it;
            }
        }
    }

    void PostApplyNormalCoalesced(DWORD tid, HWND uiHwnd) {
        if (!uiHwnd) return;
        {
            leapaper::SrwLockGuard lock(_mtx);
            if (_detaching.load(std::memory_order_acquire) || _retired.load(std::memory_order_acquire)) return;
            bool& pending = _applyPending[tid];
            if (pending) return;
            pending = true;
        }
        if (!PostMessageW(uiHwnd, kMsgApplyTapState, kApplyNormal, 0)) {
            leapaper::SrwLockGuard lock(_mtx);
            if (auto it = _applyPending.find(tid); it != _applyPending.end()) it->second = false;
        }
    }

    void DrainPendingDropsOnUiThread(DWORD tid) {
        PendingDrops drops{};
        {
            leapaper::SrwLockGuard lock(_mtx);
            auto it = _pendingDrops.find(tid);
            if (it == _pendingDrops.end()) return;
            drops = std::move(it->second);
            _pendingDrops.erase(it);
        }
        auto factories = GetUiFactoriesForCurrentThread();
        RestoreDroppedEntries(drops, factories.get());
    }

    // allowXamlWrites == false is used from the WM_NCDESTROY path only: there the window was
    // destroyed from the outside (thread exit, taskbar island teardown), so the elements may
    // already be detached from a XAML core that is being torn down. Writing dependency
    // properties then is the one call that can take the taskbar thread with it, while the
    // snapshot is worthless anyway (the element is going away), so the overrides are dropped
    // instead of written back.
    static void RestoreDroppedEntries(PendingDrops& drops, UiThreadFactories* factories,
                                      bool allowXamlWrites = true) {
        // Restore Fill and Stroke before RequestedTheme so XAML theme propagation refreshes restored brushes.
        for (auto& fill : drops.fills) {
            if (fill) ResetFillResources(*fill, factories, true, allowXamlWrites);
        }
        for (auto& stroke : drops.strokes) {
            if (!stroke) continue;
            if (allowXamlWrites) stroke->originalOpacity.Restore();
            else stroke->originalOpacity.DropSnapshot();
        }
        for (auto& root : drops.roots) {
            if (!root) continue;
            if (allowXamlWrites) root->originalTheme.Restore();
            else root->originalTheme.DropSnapshot();
        }
    }

    void CleanupThreadEntriesOnUiThread(DWORD tid, bool allowXamlWrites = true) {
        PendingDrops drops{};
        PendingDrops pendingDrops{};
        std::shared_ptr<UiThreadFactories> factoriesToDrop;
        {
            leapaper::SrwLockGuard lock(_mtx);
            for (auto it = _fills.begin(); it != _fills.end(); ) {
                if (it->second && it->second->uiThreadId == tid) {
                    drops.fills.push_back(std::move(it->second));
                    it = _fills.erase(it);
                } else ++it;
            }
            for (auto it = _strokes.begin(); it != _strokes.end(); ) {
                if (it->second && it->second->uiThreadId == tid) {
                    drops.strokes.push_back(std::move(it->second));
                    it = _strokes.erase(it);
                } else ++it;
            }
            for (auto it = _themeRoots.begin(); it != _themeRoots.end(); ) {
                if (it->second && it->second->uiThreadId == tid) {
                    drops.roots.push_back(std::move(it->second));
                    it = _themeRoots.erase(it);
                } else ++it;
            }
            if (auto pit = _pendingDrops.find(tid); pit != _pendingDrops.end()) {
                pendingDrops = std::move(pit->second);
                _pendingDrops.erase(pit);
            }
            if (auto fit = _uiFactories.find(tid); fit != _uiFactories.end()) {
                factoriesToDrop = std::move(fit->second);
                _uiFactories.erase(fit);
            }
            if (auto sit = _lastLivenessSweepTick.find(tid); sit != _lastLivenessSweepTick.end()) {
                _lastLivenessSweepTick.erase(sit);
            }
            if (auto ait = _applyPending.find(tid); ait != _applyPending.end()) {
                _applyPending.erase(ait);
            }
            PruneOrphanedHandleMappingsLocked();
        }
        RestoreDroppedEntries(drops, factoriesToDrop.get(), allowXamlWrites);
        RestoreDroppedEntries(pendingDrops, factoriesToDrop.get(), allowXamlWrites);
    }

    static LRESULT CALLBACK UiDispatchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            auto* site = reinterpret_cast<LeapaperTapSite*>(cs ? cs->lpCreateParams : nullptr);
            if (site) {
                site->AddRef();
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(site));
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        auto* site = reinterpret_cast<LeapaperTapSite*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCDESTROY) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            // A pending busy-retry timer must never outlive this window.
            for (UINT_PTR timerId = kApplyRetryTimerFirst; timerId < kApplyRetryTimerLast; ++timerId) {
                KillTimer(hwnd, timerId);
            }
            if (site) {
                const DWORD tid = GetCurrentThreadId();
                try {
                    bool wasTracked = false;
                    {
                        leapaper::SrwLockGuard lock(site->_mtx);
                        if (auto it = site->_uiWindows.find(tid); it != site->_uiWindows.end() && it->second == hwnd) {
                            site->_uiWindows.erase(it);
                            wasTracked = true;
                        }
                        if (!wasTracked &&
                            std::find(site->_pendingCleanupWindows.begin(), site->_pendingCleanupWindows.end(), hwnd) !=
                                site->_pendingCleanupWindows.end()) {
                            wasTracked = true;
                        }
                    }
                    // Only tear down this thread's XAML entries if hwnd was a tracked dispatch window.
                    // A rejected window destroyed synchronously in EnsureUiWindowForCurrentThread()
                    // must never drop the live window's restore snapshots before teardown runs.
                    if (wasTracked) {
                        // No dependency-property writes on this path: the window was destroyed from the
                        // outside, so the elements it styled may already be gone (see RestoreDroppedEntries).
                        site->CleanupThreadEntriesOnUiThread(tid, false);
                        site->AckRestoreWindowAllSessions(hwnd);
                        site->AckCleanupWindow(hwnd);
                    }
                } catch (...) {
                    // Never unwind out of Explorer's window procedure; still balance AddRef below.
                }
                site->Release();
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        try {
            if (msg == WM_TIMER) {
                const UINT_PTR timerId = static_cast<UINT_PTR>(wParam);
                if (timerId >= kApplyRetryTimerFirst && timerId < kApplyRetryTimerLast) {
                    KillTimer(hwnd, timerId);
                    if (site && !site->_retired.load(std::memory_order_acquire) &&
                        !site->_detaching.load(std::memory_order_acquire)) {
                        site->ApplyCurrentOnUiThread(
                            GetCurrentThreadId(), kApplyNormal,
                            static_cast<int>(timerId - kApplyRetryTimerFirst) + 1);
                    }
                    return 0;
                }
            }
            if (msg == kMsgApplyTapState) {
                if (site) {
                    const DWORD tid = GetCurrentThreadId();
                    if (wParam == kApplyDestroyOnly) {
                        // CleanupThreadEntriesOnUiThread(tid, true) restores Fill, Stroke and
                        // ThemeRoot overrides in-place on this UI thread; DestroyWindow then acks
                        // retirement via WM_NCDESTROY.
                        site->CleanupThreadEntriesOnUiThread(tid);
                        DestroyWindow(hwnd);
                    } else {
                        site->ApplyCurrentOnUiThread(tid, wParam);
                        if (wParam == kApplyRestoreAndAck) {
                            site->AckRestoreWindow(hwnd, static_cast<uint64_t>(lParam));
                        }
                    }
                }
                return 0;
            }
            if (msg == kMsgDrainDrops) {
                if (site) site->DrainPendingDropsOnUiThread(GetCurrentThreadId());
                return 0;
            }
            if (msg == kMsgDestroyDispatch) {
                // Restore this thread's overrides, then let WM_NCDESTROY ack the SetSite(nullptr)
                // teardown budget: one ack per marked window, from the teardown that always follows.
                if (site) site->CleanupThreadEntriesOnUiThread(GetCurrentThreadId());
                DestroyWindow(hwnd);
                return 0;
            }
        } catch (...) {
            // Never let a C++ exception unwind across Explorer's Win32 message dispatcher.
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static BOOL CALLBACK RegisterDispatchClassOnce(PINIT_ONCE, PVOID, PVOID*) {
        swprintf_s(g_dispatchWndClass, 64, L"LeapaperTapUiDispatch_%016llx",
                   static_cast<unsigned long long>(GetSelfTapHash()));
        WNDCLASSW wc{};
        wc.lpfnWndProc = UiDispatchWndProc;
        wc.hInstance = g_hInst;
        wc.lpszClassName = g_dispatchWndClass;
        RegisterClassW(&wc);
        return TRUE;
    }

    static void EnsureDispatchClassRegistered() {
        static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
        InitOnceExecuteOnce(&s_once, RegisterDispatchClassOnce, nullptr, nullptr);
    }

    HWND EnsureUiWindowForCurrentThread() {
        const DWORD tid = GetCurrentThreadId();
        {
            leapaper::SrwLockGuard lock(_mtx);
            if (_retired.load(std::memory_order_acquire) || _detaching.load(std::memory_order_acquire)) {
                return nullptr;
            }
            auto it = _uiWindows.find(tid);
            if (it != _uiWindows.end() && IsWindow(it->second)) return it->second;
        }
        EnsureDispatchClassRegistered();
        HWND hwnd = CreateWindowExW(
            0, g_dispatchWndClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hInst, this);
        if (hwnd) {
            bool destroyNow = false;
            {
                leapaper::SrwLockGuard lock(_mtx);
                if (_retired.load(std::memory_order_acquire) || _detaching.load(std::memory_order_acquire)) {
                    destroyNow = true;
                } else {
                    _uiWindows[tid] = hwnd;
                }
            }
            if (destroyNow) {
                DestroyWindow(hwnd);
                return nullptr;
            }
        }
        return hwnd;
    }

    // Publish pending windows before posting. Both SetSite(nullptr) teardown and watcher retirement
    // share _pendingCleanupWindows so the site claim is never released while any UI window still
    // holds active XAML overrides.
    void BeginUiWindowTeardown() {
        std::vector<HWND> targets;
        {
            leapaper::SrwLockGuard lock(_mtx);
            for (auto& [tid, hwnd] : _uiWindows) {
                if (hwnd && IsWindow(hwnd)) {
                    targets.push_back(hwnd);
                    _pendingCleanupWindows.push_back(hwnd);
                }
            }
            _uiWindows.clear();
        }
        for (HWND h : targets) {
            if (!PostMessageW(h, kMsgDestroyDispatch, 0, 0) && !IsWindow(h)) {
                // A full message queue is not an acknowledgement. Keep the claim while a live
                // window can still hold modified properties; its WM_NCDESTROY can release it.
                AckCleanupWindow(h);
            }
        }
    }

    void AckCleanupWindow(HWND hwnd) {
        bool releaseClaimNow = false;
        bool signalRetireNow = false;
        {
            leapaper::SrwLockGuard lock(_mtx);
            const auto it = std::find(_pendingCleanupWindows.begin(), _pendingCleanupWindows.end(), hwnd);
            if (it == _pendingCleanupWindows.end()) return;
            _pendingCleanupWindows.erase(it);
            if (!_retireInProgress && _pendingCleanupWindows.empty() && (_siteDetached || _siteRetired)) {
                releaseClaimNow = true;
                if (_signalRetireRestored && !_retireSignaled) {
                    _retireSignaled = true;
                    signalRetireNow = true;
                }
            }
        }
        if (signalRetireNow) SignalRestoredEvent();
        if (releaseClaimNow) ReleaseSiteClaim();
    }

    void AckRestoreWindow(HWND hwnd, uint64_t session) {
        bool signalNow = false;
        {
            leapaper::SrwLockGuard lock(_mtx);
            for (auto it = _pendingRestoreAcks.begin(); it != _pendingRestoreAcks.end(); ) {
                if (it->session == session) {
                    auto wit = std::find(it->windows.begin(), it->windows.end(), hwnd);
                    if (wit != it->windows.end()) {
                        it->windows.erase(wit);
                        if (it->windows.empty()) {
                            signalNow = true;
                            it = _pendingRestoreAcks.erase(it);
                            break;
                        }
                        break;
                    }
                }
                ++it;
            }
        }
        if (signalNow) SignalRestoredEvent(session);
    }

    void AckRestoreWindowAllSessions(HWND hwnd) {
        std::vector<uint64_t> completedSessions;
        {
            leapaper::SrwLockGuard lock(_mtx);
            for (auto it = _pendingRestoreAcks.begin(); it != _pendingRestoreAcks.end(); ) {
                auto wit = std::find(it->windows.begin(), it->windows.end(), hwnd);
                if (wit != it->windows.end()) {
                    it->windows.erase(wit);
                }
                if (it->windows.empty()) {
                    completedSessions.push_back(it->session);
                    it = _pendingRestoreAcks.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (uint64_t session : completedSessions) {
            SignalRestoredEvent(session);
        }
    }

    // The dispatch window of this UI thread, if it is still alive (used by the busy-retry timer).
    HWND FindUiWindowForThread(DWORD tid) {
        leapaper::SrwLockGuard lock(_mtx);
        auto it = _uiWindows.find(tid);
        if (it == _uiWindows.end() || !it->second || !IsWindow(it->second)) return nullptr;
        return it->second;
    }

    // Arm a one-shot timer that re-runs the apply on the same UI thread. Bounded by the timer id
    // range (kApplyRetryTimerFirst..kApplyRetryTimerLast) and never armed for a retired site, so
    // a writer that stays busy cannot turn this into an unbounded re-post loop. If there is no
    // dispatch window (or SetTimer fails) the update is dropped exactly as before.
    void ScheduleApplyRetry(DWORD tid, int retryAttempt) {
        if (retryAttempt < 0 ||
            retryAttempt >= static_cast<int>(kApplyRetryTimerLast - kApplyRetryTimerFirst)) {
            return;
        }
        if (_retired.load(std::memory_order_acquire)) return;
        HWND hwnd = FindUiWindowForThread(tid);
        if (!hwnd) return;
        SetTimer(hwnd, kApplyRetryTimerFirst + static_cast<UINT_PTR>(retryAttempt),
                 kApplyRetryDelayMs, nullptr);
    }

    void WalkSubtree(WUX::IDependencyObject* node, WUXM::IVisualTreeHelperStatics* vth, int depth,
                     uint64_t taskbarHwnd, uint64_t monitorId) {
        if (!node || !vth || depth > 12) return;
        TryRegisterElement(node, 0, vth, taskbarHwnd, monitorId, false);

        INT32 count = 0;
        if (FAILED(vth->GetChildrenCount(node, &count)) || count <= 0) return;
        for (INT32 i = 0; i < count; ++i) {
            ComPtr<WUX::IDependencyObject> child;
            if (SUCCEEDED(vth->GetChild(node, i, &child)) && child) {
                WalkSubtree(child.Get(), vth, depth + 1, taskbarHwnd, monitorId);
            }
        }
    }

    InstanceHandle RegisterThemeRoot(WUX::IDependencyObject* depObj, InstanceHandle diagHandle,
                                     HWND islandHwnd = nullptr, uint64_t taskbarHwnd = 0, uint64_t monitorId = 0,
                                     bool postApply = true) {
        if (!depObj) return 0;
        ComPtr<WUX::IFrameworkElement2> fe2;
        if (FAILED(depObj->QueryInterface(IID_PPV_ARGS(&fe2))) || !fe2) return 0;

        HWND uiHwnd = EnsureUiWindowForCurrentThread();
        if (!uiHwnd) return 0;
        const DWORD tid = GetCurrentThreadId();

        ComPtr<IUnknown> unk;
        depObj->QueryInterface(IID_PPV_ARGS(&unk));
        InstanceHandle key = unk ? reinterpret_cast<InstanceHandle>(unk.Get()) : diagHandle;
        if (key == 0) return 0;

        bool registered = false;
        {
            leapaper::SrwLockGuard lock(_mtx);
            if (!_detaching.load(std::memory_order_acquire) &&
                !_retired.load(std::memory_order_acquire) &&
                _uiWindows.find(tid) != _uiWindows.end()) {
                if (diagHandle != 0) {
                    _handleToKey[diagHandle] = key;
                }
                auto it = _themeRoots.find(key);
                if (it == _themeRoots.end()) {
                    auto entry = std::make_shared<ThemeRootEntry>();
                    entry->key = key;
                    entry->islandHwnd = islandHwnd;
                    entry->taskbarHwnd = taskbarHwnd;
                    entry->monitorId = monitorId;
                    entry->fe2 = fe2;
                    entry->depObj = depObj;
                    entry->uiThreadId = tid;
                    _themeRoots[key] = std::move(entry);
                } else {
                    it->second->uiThreadId = tid;
                    if (islandHwnd) it->second->islandHwnd = islandHwnd;
                    if (taskbarHwnd != 0) it->second->taskbarHwnd = taskbarHwnd;
                    if (monitorId != 0) it->second->monitorId = monitorId;
                    if (!it->second->depObj) it->second->depObj = depObj;
                }
                if (taskbarHwnd != 0 || monitorId != 0) {
                    for (auto& [fk, f] : _fills) {
                        if (f && f->themeRootKey == key) {
                            if (taskbarHwnd != 0 && f->taskbarHwnd == 0) f->taskbarHwnd = taskbarHwnd;
                            if (monitorId != 0 && f->monitorId == 0) f->monitorId = monitorId;
                        }
                    }
                    for (auto& [sk, s] : _strokes) {
                        if (s && s->themeRootKey == key) {
                            if (taskbarHwnd != 0 && s->taskbarHwnd == 0) s->taskbarHwnd = taskbarHwnd;
                            if (monitorId != 0 && s->monitorId == 0) s->monitorId = monitorId;
                        }
                    }
                }
                registered = true;
            }
        }
        if (!registered) return 0;
        if (postApply) {
            PostMessageW(uiHwnd, kMsgApplyTapState, kApplyNormal, 0);
        }
        return key;
    }

    void TryRegisterElement(WUX::IDependencyObject* depObj, InstanceHandle diagHandle,
                            WUXM::IVisualTreeHelperStatics* vth, uint64_t taskbarHwnd, uint64_t monitorId,
                            bool postApply = true) {
        if (!depObj) return;
        ComPtr<WUX::IFrameworkElement> fe;
        if (FAILED(depObj->QueryInterface(IID_PPV_ARGS(&fe))) || !fe) return;

        HSTRING hName = nullptr;
        if (FAILED(fe->get_Name(&hName)) || !hName) return;
        const wchar_t* name = WindowsGetStringRawBuffer(hName, nullptr);
        const bool isFill   = (name && wcscmp(name, L"BackgroundFill") == 0);
        const bool isStroke = (name && wcscmp(name, L"BackgroundStroke") == 0);
        WindowsDeleteString(hName);

        if (!isFill && !isStroke) return;

        ComPtr<WUX::IUIElement> ui;
        if (FAILED(depObj->QueryInterface(IID_PPV_ARGS(&ui))) || !ui) return;

        HWND uiHwnd = EnsureUiWindowForCurrentThread();
        if (!uiHwnd) return;
        const DWORD tid = GetCurrentThreadId();

        ComPtr<IUnknown> unk;
        depObj->QueryInterface(IID_PPV_ARGS(&unk));
        InstanceHandle key = unk ? reinterpret_cast<InstanceHandle>(unk.Get()) : diagHandle;
        if (key == 0) return;

        // Fast path: skip the 32-level WinRT ancestor walk when this element is already tracked on
        // this UI thread with resolved target IDs.
        bool alreadyReady = false;
        {
            leapaper::SrwLockGuard lock(_mtx);
            if (_detaching.load(std::memory_order_acquire) || _retired.load(std::memory_order_acquire) ||
                _uiWindows.find(tid) == _uiWindows.end()) {
                return;
            }
            auto tryFastUpdate = [&](auto& map) -> bool {
                auto it = map.find(key);
                if (it == map.end() || !it->second) return false;
                auto& entry = *it->second;
                if (entry.themeRootKey == 0) return false;
                if ((taskbarHwnd != 0 && entry.taskbarHwnd == 0) || (monitorId != 0 && entry.monitorId == 0)) {
                    entry.taskbarHwnd = taskbarHwnd ? taskbarHwnd : entry.taskbarHwnd;
                    entry.monitorId = monitorId ? monitorId : entry.monitorId;
                }
                if (entry.taskbarHwnd == 0 && entry.monitorId == 0) return false;
                entry.uiThreadId = tid;
                if (diagHandle != 0) _handleToKey[diagHandle] = key;
                return true;
            };
            alreadyReady = isFill ? tryFastUpdate(_fills) : tryFastUpdate(_strokes);
        }
        if (alreadyReady) {
            if (postApply) PostApplyNormalCoalesced(tid, uiHwnd);
            return;
        }

        InstanceHandle rootKey = 0;
        bool hasTaskbarAncestor = (taskbarHwnd != 0 || monitorId != 0);
        if (vth) {
            // Single upward walk: reject HoverFlyout descendants, verify a taskbar ancestor, and
            // locate the topmost IFrameworkElement2 theme root in one pass.
            ComPtr<WUX::IDependencyObject> cur = depObj;
            ComPtr<WUX::IDependencyObject> topRoot;
            for (int depth = 0; depth < 32 && cur; ++depth) {
                ComPtr<WUX::IDependencyObject> up;
                if (FAILED(vth->GetParent(cur.Get(), &up)) || !up) break;
                if (depth < 16 || !hasTaskbarAncestor) {
                    HSTRING hClass = nullptr;
                    if (SUCCEEDED(up->GetRuntimeClassName(&hClass)) && hClass) {
                        const wchar_t* cls = WindowsGetStringRawBuffer(hClass, nullptr);
                        const bool isHoverFlyout = (depth < 16 && cls && wcsstr(cls, L"HoverFlyout") != nullptr);
                        if (!isHoverFlyout && !hasTaskbarAncestor && cls &&
                            (wcsstr(cls, L"TaskbarFrame") != nullptr ||
                             wcsstr(cls, L"TaskbarBackground") != nullptr ||
                             wcsstr(cls, L"Taskbar.") != nullptr)) {
                            hasTaskbarAncestor = true;
                        }
                        WindowsDeleteString(hClass);
                        if (isHoverFlyout) return;
                    }
                }
                ComPtr<WUX::IFrameworkElement2> fe2Check;
                if (SUCCEEDED(up.As(&fe2Check)) && fe2Check) {
                    topRoot = up;
                }
                cur = up;
            }
            if (!hasTaskbarAncestor && topRoot) {
                ComPtr<IUnknown> rootUnk;
                topRoot->QueryInterface(IID_PPV_ARGS(&rootUnk));
                if (rootUnk) {
                    const InstanceHandle topKey = reinterpret_cast<InstanceHandle>(rootUnk.Get());
                    leapaper::SrwLockGuard lock(_mtx);
                    hasTaskbarAncestor = (_themeRoots.find(topKey) != _themeRoots.end());
                }
            }
            if (!hasTaskbarAncestor) return;
            if (topRoot) {
                rootKey = RegisterThemeRoot(topRoot.Get(), 0, nullptr, taskbarHwnd, monitorId, false);
            }
        } else if (!hasTaskbarAncestor) {
            return;
        }

        auto upsertEntry = [&](auto& map, auto assignUi) -> bool {
            leapaper::SrwLockGuard lock(_mtx);
            if (_detaching.load(std::memory_order_acquire) ||
                _retired.load(std::memory_order_acquire) ||
                _uiWindows.find(tid) == _uiWindows.end()) {
                return false;
            }
            if (diagHandle != 0) {
                _handleToKey[diagHandle] = key;
            }
            uint64_t resolvedTb = taskbarHwnd;
            uint64_t resolvedMon = monitorId;
            if ((resolvedTb == 0 || resolvedMon == 0) && rootKey != 0) {
                if (auto rit = _themeRoots.find(rootKey); rit != _themeRoots.end() && rit->second) {
                    if (resolvedTb == 0) resolvedTb = rit->second->taskbarHwnd;
                    if (resolvedMon == 0) resolvedMon = rit->second->monitorId;
                }
            }
            auto it = map.find(key);
            if (it == map.end()) {
                using EntryT = typename std::remove_reference_t<decltype(map)>::mapped_type::element_type;
                auto entry = std::make_shared<EntryT>();
                entry->key = key;
                entry->themeRootKey = rootKey;
                entry->taskbarHwnd = resolvedTb;
                entry->monitorId = resolvedMon;
                assignUi(*entry);
                entry->uiThreadId = tid;
                map[key] = std::move(entry);
            } else {
                it->second->uiThreadId = tid;
                if (rootKey != 0) it->second->themeRootKey = rootKey;
                if (resolvedTb != 0) it->second->taskbarHwnd = resolvedTb;
                if (resolvedMon != 0) it->second->monitorId = resolvedMon;
            }
            return true;
        };

        const bool registered = isFill
            ? upsertEntry(_fills, [&](FillEntry& e) { e.fillUi = ui; })
            : upsertEntry(_strokes, [&](StrokeEntry& e) { e.ui = ui; });
        if (registered && postApply) {
            PostApplyNormalCoalesced(tid, uiHwnd);
        }
    }

    void CloseSharedState() {
        leapaper::SrwLockGuard lock(_ipcMtx);
        if (_ipcView) { UnmapViewOfFile(_ipcView); _ipcView = nullptr; }
        if (_ipcMap)  { CloseHandle(_ipcMap);      _ipcMap = nullptr; }
    }

    enum class ReadResult { Ok, Busy, Unavailable };

    ReadResult ReadSharedStateEx(leapaper::TapSharedState& out) {
        leapaper::SrwLockGuard lock(_ipcMtx);
        if (!_ipcView) {
            _ipcMap = OpenFileMappingW(FILE_MAP_READ, FALSE, leapaper::kTapIpcMapName);
            if (!_ipcMap) return ReadResult::Unavailable;
            _ipcView = MapViewOfFile(_ipcMap, FILE_MAP_READ, 0, 0, sizeof(leapaper::TapSharedState));
            if (!_ipcView) {
                CloseHandle(_ipcMap);
                _ipcMap = nullptr;
                return ReadResult::Unavailable;
            }
        }
        const auto* shared = reinterpret_cast<const volatile leapaper::TapSharedState*>(_ipcView);
        for (int tries = 0; tries < 16; ++tries) {
            const uint32_t gen1 = shared->generation;
            if ((gen1 & 1u) != 0) {
                if (tries < 8) YieldProcessor();
                else SwitchToThread();
                continue;
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            out.version         = shared->version;
            out.hostPid         = shared->hostPid;
            out.hostHwnd        = shared->hostHwnd;
            out.sessionId       = shared->sessionId;
            out.expectedTapHash = shared->expectedTapHash;
            out.generation      = gen1;
            out.forceNonce      = shared->forceNonce;
            out.enabled         = shared->enabled;
            out.isDarkTheme     = shared->isDarkTheme;
            out.iconStyle       = shared->iconStyle;
            out.style           = shared->style;
            out.showBorder      = shared->showBorder;
            out.restoreAll      = shared->restoreAll;
            out.hostExiting     = shared->hostExiting;
            const uint32_t mCount = (shared->monitorCount <= leapaper::kMaxTapMonitors)
                ? shared->monitorCount
                : leapaper::kMaxTapMonitors;
            out.monitorCount = mCount;
            for (uint32_t i = 0; i < mCount; ++i) {
                out.monitors[i].taskbarHwnd = shared->monitors[i].taskbarHwnd;
                out.monitors[i].monitorId   = shared->monitors[i].monitorId;
                out.monitors[i].style       = shared->monitors[i].style;
                out.monitors[i].showBorder  = shared->monitors[i].showBorder;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (shared->generation == gen1) {
                return (out.version == leapaper::kTapIpcVersion) ? ReadResult::Ok : ReadResult::Unavailable;
            }
        }
        return ReadResult::Busy;
    }

    bool ReadSharedState(leapaper::TapSharedState& out) {
        return ReadSharedStateEx(out) == ReadResult::Ok;
    }

    static void DetachAndReleaseSprite(FillEntry& entry, UiThreadFactories* factories = nullptr,
                                       bool allowXamlWrites = true) {
        if (allowXamlWrites) {
            if (entry.sprite) {
                entry.sprite->put_Brush(nullptr);
            }
            if (entry.spriteVisual) {
                entry.spriteVisual->put_IsVisible(FALSE);
            }
            if (entry.spriteAttached && entry.fillUi) {
                SetElementChildBackdropVisual(entry.fillUi.Get(), nullptr, factories);
            }
        }
        // The sprite references are released below either way, so the attachment cannot survive.
        entry.spriteAttached = false;
        CloseAndResetComPtr(entry.activeEffectBrush);
        CloseAndResetComPtr(entry.activeBackdropBrush);
        CloseAndResetComPtr(entry.spriteVisual);
        CloseAndResetComPtr(entry.sprite);
    }

    static bool EnsureAttachedSprite(FillEntry& entry, UiThreadFactories& factories) {
        if (!entry.fillUi) return false;
        if (!entry.compositor) {
            entry.compositor = GetCompositorForElement(entry.fillUi.Get(), factories);
            if (!entry.compositor) return false;
        }
        if (!entry.sprite || !entry.spriteVisual) {
            ComPtr<WUC::ISpriteVisual> newSprite;
            ComPtr<WUC::IVisual> newVisual;
            if (FAILED(entry.compositor->CreateSpriteVisual(&newSprite)) || !newSprite ||
                FAILED(newSprite.As(&newVisual)) || !newVisual) {
                CloseAndResetComPtr(newSprite);
                return false;
            }
            ComPtr<WUC::IVisual2> visual2;
            if (SUCCEEDED(newVisual.As(&visual2)) && visual2) {
                WFN::Vector2 relSize{ 1.0f, 1.0f };
                visual2->put_RelativeSizeAdjustment(relSize);
            }
            entry.sprite = std::move(newSprite);
            entry.spriteVisual = std::move(newVisual);
            entry.spriteAttached = false;
        }
        if (!entry.spriteAttached) {
            if (FAILED(SetElementChildBackdropVisual(entry.fillUi.Get(), entry.spriteVisual.Get(), &factories))) {
                return false;
            }
            entry.spriteAttached = true;
        }
        return true;
    }

    static HRESULT ApplyOpacity(WUX::IUIElement* ui, OriginalProperty& original,
                                UiThreadFactories& factories, double opacity) {
        auto* prop = factories.GetOpacityProp();
        if (!prop) return E_FAIL;
        const HRESULT capHr = original.Capture(ui, prop, factories);
        if (FAILED(capHr)) return capHr;
        const HRESULT hr = ui->put_Opacity(opacity);
        if (SUCCEEDED(hr)) original.changed = true;
        return hr;
    }

    static HRESULT ShowFill(FillEntry& entry, UiThreadFactories& factories) {
        auto* prop = factories.GetVisibilityProp();
        if (!prop) return E_FAIL;
        const HRESULT capHr = entry.originalVisibility.Capture(entry.fillUi.Get(), prop, factories);
        if (FAILED(capHr)) return capHr;
        const HRESULT hr = entry.fillUi->put_Visibility(WUX::Visibility_Visible);
        if (SUCCEEDED(hr)) entry.originalVisibility.changed = true;
        return hr;
    }

    static bool ResetFillResources(FillEntry& entry, UiThreadFactories* factories = nullptr,
                                   bool releaseFactories = true, bool allowXamlWrites = true) {
        DetachAndReleaseSprite(entry, factories, allowXamlWrites);
        HRESULT hrFill = S_OK;
        HRESULT hrVis  = S_OK;
        HRESULT hrOp   = S_OK;
        if (allowXamlWrites) {
            hrFill = entry.originalFill.Restore();
            hrVis  = entry.originalVisibility.Restore();
            hrOp   = entry.originalOpacity.Restore();
        } else {
            entry.originalFill.DropSnapshot();
            entry.originalVisibility.DropSnapshot();
            entry.originalOpacity.DropSnapshot();
        }
        if (releaseFactories) {
            entry.cachedBlurFactory.Reset();
            entry.cachedDarkAcrylicFactory.Reset();
            entry.cachedLightAcrylicFactory.Reset();
            entry.compositor.Reset();
        }
        entry.lastAppliedStyle = UINT32_MAX;
        entry.lastForceNonce = 0;
        entry.lastDarkFrost = -1;
        return !IsDeadObjectHr(hrFill) && !IsDeadObjectHr(hrVis) && !IsDeadObjectHr(hrOp);
    }

    static bool ApplyThemeRootOnUiThread(
        ThemeRootEntry& entry,
        const leapaper::TapSharedState& st,
        UiThreadFactories& factories,
        bool& outThemeChanged) {
        outThemeChanged = false;
        if (!entry.fe2) return false;

        const int targetIconStyle = (st.restoreAll || st.hostExiting || !st.enabled)
            ? static_cast<int>(leapaper::TAP_ICON_AUTO)
            : static_cast<int>(st.iconStyle);
        const bool forced = (st.forceNonce != entry.lastForceNonce);

        if (!forced && !st.hostExiting && !st.restoreAll && entry.lastAppliedIconStyle == targetIconStyle) {
            WUX::ElementTheme curTheme = WUX::ElementTheme_Default;
            HRESULT hr = entry.fe2->get_RequestedTheme(&curTheme);
            return !IsDeadObjectHr(hr);
        }

        if (targetIconStyle == static_cast<int>(leapaper::TAP_ICON_AUTO)) {
            const bool wasOverridden = entry.originalTheme.changed;
            const HRESULT hr = entry.originalTheme.Restore();
            if (SUCCEEDED(hr)) {
                entry.lastAppliedIconStyle = targetIconStyle;
                entry.lastForceNonce = st.forceNonce;
                outThemeChanged = wasOverridden;
            }
            return !IsDeadObjectHr(hr);
        }

        const WUX::ElementTheme wantTheme = (targetIconStyle == static_cast<int>(leapaper::TAP_ICON_LIGHT))
            ? WUX::ElementTheme_Dark : WUX::ElementTheme_Light;
        const bool changed = !entry.originalTheme.changed || entry.lastAppliedIconStyle != targetIconStyle;
        // On a forced reassert where RequestedTheme is still our override, skip the WinRT write so
        // unchanged monitors do not trigger a full XAML theme-resource cascade on Explorer's UI thread.
        if (!changed && !st.hostExiting && !st.restoreAll) {
            WUX::ElementTheme curTheme = WUX::ElementTheme_Default;
            const HRESULT readHr = entry.fe2->get_RequestedTheme(&curTheme);
            if (SUCCEEDED(readHr) && curTheme == wantTheme) {
                entry.lastForceNonce = st.forceNonce;
                return true;
            }
            if (IsDeadObjectHr(readHr)) return false;
        }
        auto* prop = factories.GetRequestedThemeProp();
        if (!prop) return true;
        const HRESULT capHr = entry.originalTheme.Capture(entry.depObj.Get(), prop, factories);
        if (FAILED(capHr)) return !IsDeadObjectHr(capHr);
        const HRESULT hr = entry.fe2->put_RequestedTheme(wantTheme);
        if (SUCCEEDED(hr)) {
            entry.originalTheme.changed = true;
            entry.lastAppliedIconStyle = targetIconStyle;
            entry.lastForceNonce = st.forceNonce;
            outThemeChanged = changed;
        }
        return !IsDeadObjectHr(hr);
    }

    static bool ApplyFillOnUiThread(
        FillEntry& entry,
        const leapaper::TapSharedState& st,
        UiThreadFactories& factories,
        bool forceRefresh) {
        if (!entry.fillUi) return false;

        uint32_t effStyle = leapaper::TAP_STYLE_NORMAL;
        uint32_t effBorder = 1;
        ResolveMonitorAppearance(st, entry.taskbarHwnd, entry.monitorId, effStyle, effBorder);

        const bool isAcrylic = (effStyle == leapaper::TAP_STYLE_ACRYLIC);
        const bool isDark = (st.isDarkTheme != 0);
        // Match Acrylic frosted tint polarity to effective icon contrast so icons always stay crisp.
        const bool darkFrost = (st.iconStyle == leapaper::TAP_ICON_LIGHT)
            ? true
            : (st.iconStyle == leapaper::TAP_ICON_DARK ? false : isDark);
        const int targetFrostKey = isAcrylic ? (darkFrost ? 1 : 0) : -1;

        const bool forced = forceRefresh || (st.forceNonce != entry.lastForceNonce);
        const bool frostChanged = (isAcrylic && entry.lastDarkFrost != targetFrostKey);
        if (!forced && !frostChanged && !st.hostExiting && !st.restoreAll && entry.lastAppliedStyle == effStyle) {
            if ((effStyle != leapaper::TAP_STYLE_BLUR && effStyle != leapaper::TAP_STYLE_ACRYLIC) ||
                (entry.sprite && entry.spriteAttached)) {
                return true;
            }
        }
        // Past this point the entry is touched through XAML, which is the liveness signal that keeps
        // the periodic sweep off this entry for another interval.
        entry.lastSeenTick = GetTickCount64();

        if (effStyle == leapaper::TAP_STYLE_NORMAL) {
            // Release cached effect factories only on disable/restore/exit; keep them across transient
            // Normal states (e.g. dynamic maximized/start = Normal) to avoid shader recompilation.
            const bool releaseFactories = (!st.enabled || st.restoreAll || st.hostExiting);
            const bool alive = ResetFillResources(entry, &factories, releaseFactories);
            entry.lastAppliedStyle = effStyle;
            entry.lastForceNonce = st.forceNonce;
            entry.lastDarkFrost = -1;
            return alive;
        }

        if (effStyle == leapaper::TAP_STYLE_CLEAR) {
            DetachAndReleaseSprite(entry, &factories);
            const HRESULT hrFill = entry.originalFill.Restore();
            const HRESULT hrVis  = entry.originalVisibility.Restore();
            const HRESULT hrOp   = ApplyOpacity(entry.fillUi.Get(), entry.originalOpacity, factories, 0.0);
            if (SUCCEEDED(hrOp)) {
                entry.lastAppliedStyle = effStyle;
                entry.lastForceNonce = st.forceNonce;
                entry.lastDarkFrost = -1;
            }
            return !IsDeadObjectHr(hrFill) && !IsDeadObjectHr(hrVis) && !IsDeadObjectHr(hrOp);
        }

        // Unified CreateBackdropBrush() pipeline over transparent Fill:
        // - TAP_STYLE_BLUR:    5.0px pure optical glass blur (zero tint overlay)
        // - TAP_STYLE_ACRYLIC: 30.0px deep diffusion + in-shader CLSID_D2D1Flood + CLSID_D2D1Composite frosted tint
        const bool styleOrTintChanged = (entry.lastAppliedStyle != effStyle || frostChanged);
        if (styleOrTintChanged) {
            // Re-attach a fresh SpriteVisual on style/tint transition so DWM never retains stale backdrop shader state
            DetachAndReleaseSprite(entry, &factories);
        }

        for (int attempt = 0; attempt < 2; ++attempt) {
            const bool wasAttached = entry.spriteAttached;
            if (!EnsureAttachedSprite(entry, factories) || !entry.compositor) {
                ResetFillResources(entry, &factories, true);
                continue;
            }
            if (forced && wasAttached) {
                if (FAILED(SetElementChildBackdropVisual(entry.fillUi.Get(), entry.spriteVisual.Get(), &factories))) {
                    ResetFillResources(entry, &factories, true);
                    continue;
                }
            }

            ComPtr<WUC::ICompositionBrush> targetBrush;
            ComPtr<WUC::ICompositionBackdropBrush> bdBrush;
            const bool canReuseEffectBrush = (!styleOrTintChanged &&
                                              entry.activeEffectBrush &&
                                              entry.activeBackdropBrush);
            if (canReuseEffectBrush) {
                targetBrush = entry.activeEffectBrush;
                bdBrush = entry.activeBackdropBrush;
            } else {
                ComPtr<WUC::ICompositionEffectFactory> targetFactory;
                if (isAcrylic) {
                    ComPtr<WUC::ICompositionEffectFactory>& acrylicSlot =
                        darkFrost ? entry.cachedDarkAcrylicFactory : entry.cachedLightAcrylicFactory;
                    if (!acrylicSlot) {
                        acrylicSlot = CreateBackdropEffectFactory(
                            entry.compositor.Get(), true, darkFrost, factories);
                    }
                    targetFactory = acrylicSlot;
                } else {
                    if (!entry.cachedBlurFactory) {
                        entry.cachedBlurFactory = CreateBackdropEffectFactory(
                            entry.compositor.Get(), false, darkFrost, factories);
                    }
                    targetFactory = entry.cachedBlurFactory;
                }
                targetBrush = CreateFreshBlurBrush(
                    entry.compositor.Get(),
                    targetFactory.Get(),
                    &bdBrush);
                if (!targetBrush) {
                    ResetFillResources(entry, &factories, true);
                    continue;
                }
            }

            if (!entry.fillShape) entry.fillUi.As(&entry.fillShape);
            auto* fillProp = factories.GetFillProp();
            auto* brush = factories.GetTransparentBrush();
            if (!entry.fillShape || !fillProp || !brush) {
                ResetFillResources(entry, &factories, true);
                return true;
            }
            const HRESULT hrCapFill = entry.originalFill.Capture(entry.fillUi.Get(), fillProp, factories);
            if (FAILED(hrCapFill)) {
                ResetFillResources(entry, &factories, true);
                return !IsDeadObjectHr(hrCapFill);
            }
            const HRESULT hrPutFill = entry.fillShape->put_Fill(brush);
            if (FAILED(hrPutFill)) {
                ResetFillResources(entry, &factories, true);
                return !IsDeadObjectHr(hrPutFill);
            }
            entry.originalFill.changed = true;

            HRESULT hr2 = entry.sprite->put_Brush(targetBrush.Get());
            HRESULT hr3 = entry.spriteVisual->put_IsVisible(TRUE);
            HRESULT hrVis = ShowFill(entry, factories);
            HRESULT hr1 = ApplyOpacity(entry.fillUi.Get(), entry.originalOpacity, factories, 1.0);
            if (SUCCEEDED(hrVis) && SUCCEEDED(hr1) && SUCCEEDED(hr2) && SUCCEEDED(hr3)) {
                if (!canReuseEffectBrush) {
                    CloseAndResetComPtr(entry.activeEffectBrush);
                    CloseAndResetComPtr(entry.activeBackdropBrush);
                    entry.activeEffectBrush = targetBrush;
                    entry.activeBackdropBrush = bdBrush;
                }
                entry.lastAppliedStyle = effStyle;
                entry.lastForceNonce = st.forceNonce;
                entry.lastDarkFrost = targetFrostKey;
                return true;
            }
            // Detach sprite->put_Brush(nullptr) before closing local targetBrush/bdBrush so the
            // sprite never briefly references an already-closed composition brush.
            const bool dead = IsDeadObjectHr(hrVis) || IsDeadObjectHr(hr1) || IsDeadObjectHr(hr2) || IsDeadObjectHr(hr3);
            ResetFillResources(entry, &factories, true);
            if (!canReuseEffectBrush) {
                CloseAndResetComPtr(targetBrush);
                CloseAndResetComPtr(bdBrush);
            }
            if (dead) return false;
        }
        return true;
    }

    static bool ApplyStrokeOnUiThread(
        StrokeEntry& entry,
        const leapaper::TapSharedState& st,
        UiThreadFactories& factories,
        bool forceRefresh) {
        if (!entry.ui) return false;
        uint32_t effStyle = leapaper::TAP_STYLE_NORMAL;
        uint32_t effBorder = 1;
        ResolveMonitorAppearance(st, entry.taskbarHwnd, entry.monitorId, effStyle, effBorder);
        const int wantShow = (effBorder != 0) ? 1 : 0;
        const bool forced = forceRefresh || (st.forceNonce != entry.lastForceNonce);
        if (!forced && !st.hostExiting && !st.restoreAll && entry.lastWantShow == wantShow) return true;
        entry.lastSeenTick = GetTickCount64();
        if (forced && !st.hostExiting && !st.restoreAll && entry.lastWantShow == wantShow && wantShow == 0) {
            double curOpacity = 1.0;
            const HRESULT readHr = entry.ui->get_Opacity(&curOpacity);
            if (SUCCEEDED(readHr) && curOpacity < 0.01) {
                entry.lastForceNonce = st.forceNonce;
                return true;
            }
            if (IsDeadObjectHr(readHr)) return false;
        }
        const HRESULT hr = wantShow ? entry.originalOpacity.Restore()
            : ApplyOpacity(entry.ui.Get(), entry.originalOpacity, factories, 0.0);
        if (SUCCEEDED(hr)) {
            entry.lastWantShow = wantShow;
            entry.lastForceNonce = st.forceNonce;
        }
        return !IsDeadObjectHr(hr);
    }

    // Low-frequency liveness probe for entries whose apply path has been short-circuited (TB-02).
    // Only the cheapest read that fails on a closed XAML object is used, and dead keys are appended
    // to deadFills/deadStrokes so the caller's existing removal path reclaims them. Entries are
    // never removed here, so the normal apply logic and its early-exit conditions are untouched.
    static void ProbeStaleEntries(
        const std::vector<std::shared_ptr<FillEntry>>& fillsRef,
        const std::vector<std::shared_ptr<StrokeEntry>>& strokesRef,
        uint64_t nowTick,
        std::vector<InstanceHandle>& deadFills,
        std::vector<InstanceHandle>& deadStrokes) {
        for (const auto& entry : fillsRef) {
            if (!entry || nowTick <= entry->lastSeenTick ||
                nowTick - entry->lastSeenTick < kEntryLivenessSweepMs ||
                std::find(deadFills.begin(), deadFills.end(), entry->key) != deadFills.end()) {
                continue;
            }
            HRESULT hr = E_FAIL;
            if (entry->fillShape) {
                ComPtr<WUXM::IBrush> liveFill;
                hr = entry->fillShape->get_Fill(&liveFill);
            } else if (entry->fillUi) {
                WUX::Visibility vis = WUX::Visibility_Visible;
                hr = entry->fillUi->get_Visibility(&vis);
            }
            if (IsDeadObjectHr(hr)) deadFills.push_back(entry->key);
            else entry->lastSeenTick = GetTickCount64();
        }
        for (const auto& entry : strokesRef) {
            if (!entry || nowTick <= entry->lastSeenTick ||
                nowTick - entry->lastSeenTick < kEntryLivenessSweepMs ||
                std::find(deadStrokes.begin(), deadStrokes.end(), entry->key) != deadStrokes.end()) {
                continue;
            }
            HRESULT hr = E_FAIL;
            if (entry->ui) {
                double opacity = 1.0;
                hr = entry->ui->get_Opacity(&opacity);
            }
            if (IsDeadObjectHr(hr)) deadStrokes.push_back(entry->key);
            else entry->lastSeenTick = GetTickCount64();
        }
    }

    bool DispatchUpdate(WPARAM mode, uint64_t session = 0) {
        const bool isRetire = (mode == kApplyDestroyOnly);
        const bool trackRestoreAck = (mode == kApplyRestoreAndAck);
        std::vector<HWND> targets;
        {
            leapaper::SrwLockGuard lock(_mtx);
            targets.reserve(_uiWindows.size());
            for (const auto& [tid, hwnd] : _uiWindows) {
                if (hwnd && IsWindow(hwnd)) {
                    targets.push_back(hwnd);
                    if (isRetire) _pendingCleanupWindows.push_back(hwnd);
                }
            }
            if (isRetire) {
                _uiWindows.clear();
                _handleToKey.clear();
                _sourceIslandHwnds.clear();
                _hasPendingSourceIslands.store(false, std::memory_order_release);
            }
            if (trackRestoreAck && !targets.empty()) {
                _pendingRestoreAcks.push_back(PendingRestoreAck{ session, targets });
            }
        }
        if (trackRestoreAck && targets.empty()) {
            SignalRestoredEvent(session);
        }
        for (HWND hwnd : targets) {
            if (!PostMessageW(hwnd, kMsgApplyTapState, mode, static_cast<LPARAM>(session))) {
                if (trackRestoreAck) {
                    AckRestoreWindow(hwnd, session);
                } else if (isRetire && !IsWindow(hwnd)) {
                    AckCleanupWindow(hwnd);
                }
            }
        }
        if (isRetire) {
            bool finishRetireNow = false;
            {
                leapaper::SrwLockGuard lock(_mtx);
                _siteRetired = true;
                _retireInProgress = false;
                if (!_retireSignaled && _pendingCleanupWindows.empty()) {
                    _retireSignaled = true;
                    finishRetireNow = true;
                }
            }
            if (finishRetireNow) {
                SignalRestoredEvent();
                ReleaseSiteClaim();
            }
        }
        return !targets.empty();
    }

    struct WatcherArgs {
        LeapaperTapSite* site = nullptr;
        HANDLE stop = nullptr;
        ~WatcherArgs() { if (stop) CloseHandle(stop); }
    };

    bool StartWatcher() {
        if (_watcherThread) return true;
        _stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!_stopEvent) return false;
        std::unique_ptr<WatcherArgs> args(new (std::nothrow) WatcherArgs());
        if (args) {
            args->site = this;
            if (DuplicateHandle(GetCurrentProcess(), _stopEvent, GetCurrentProcess(), &args->stop, 0,
                                FALSE, DUPLICATE_SAME_ACCESS)) {
                AddRef();
                auto* raw = args.release();
                _watcherThread = CreateThread(nullptr, 0, WatcherThreadProc, raw, 0, nullptr);
                if (_watcherThread) return true;
                delete raw;
                Release();
            }
        }
        CloseHandle(_stopEvent);
        _stopEvent = nullptr;
        return false;
    }

    void StopWatcher() {
        if (_stopEvent) SetEvent(_stopEvent);
        if (_watcherThread) {
            // This runs on Explorer's XAML UI thread whenever SetSite(nullptr) arrives, so the wait
            // is bounded tightly: if the watcher already entered retirement it may be calling
            // UnadviseVisualTreeChange, so do not stall the UI thread waiting on it.
            if (!_retired.load(std::memory_order_acquire) &&
                GetThreadId(_watcherThread) != GetCurrentThreadId()) {
                WaitForSingleObject(_watcherThread, 200);
            }
            CloseHandle(_watcherThread);
            _watcherThread = nullptr;
        }
        if (_stopEvent) {
            CloseHandle(_stopEvent);
            _stopEvent = nullptr;
        }
    }

    static DWORD WINAPI WatcherThreadProc(LPVOID param) {
        std::unique_ptr<WatcherArgs> args(static_cast<WatcherArgs*>(param));
        auto* self = args->site;
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const uint64_t selfHash = GetSelfTapHash();
        wchar_t updateName[128]{};
        leapaper::FormatTapUpdateEventName(selfHash, updateName, ARRAYSIZE(updateName));
        HANDLE updateEvt = CreateEventW(nullptr, FALSE, FALSE, updateName);
        if (!updateEvt && GetLastError() == ERROR_ACCESS_DENIED) {
            updateEvt = OpenEventW(SYNCHRONIZE, FALSE, updateName);
        }
        // Listen to the legacy upgrade event as well, for downgrades / hot swaps.
        // Share it only when a different host version is actually starting, not on each update.
        HANDLE legacyUpdateEvt = CreateEventW(nullptr, FALSE, FALSE, leapaper::kTapUpdateEvtName);
        if (!legacyUpdateEvt && GetLastError() == ERROR_ACCESS_DENIED) {
            legacyUpdateEvt = OpenEventW(SYNCHRONIZE, FALSE, leapaper::kTapUpdateEvtName);
        }
        HANDLE hostProc = nullptr;
        HWND hostHwnd = nullptr;
        uint32_t trackedPid = 0;
        uint64_t trackedSessionId = 0;
        uint64_t lastExitedSessionId = 0;
        uint32_t lastAppliedGen = 0;
        uint32_t pendingUiRetries = 0;
        uint32_t busyStreak = 0;
        bool restoredAfterExit = false;

        try {
        while (true) {
            // StopWatcher() only waits briefly now, so check the authoritative signal up front:
            // once the site asked this thread to stop, no further read/apply work is useful.
            if (WaitForSingleObject(args->stop, 0) == WAIT_OBJECT_0) break;
            bool busyRetry = false;
            bool pendingUiAttach = false;
            leapaper::TapSharedState st{};
            ReadResult rr = self->ReadSharedStateEx(st);
            if (rr == ReadResult::Busy) {
                // A writer that stopped between the odd and the even half of the seqlock edit
                // would otherwise leave this thread retrying at 40 Hz inside explorer.exe for
                // the rest of the session. Treat a stuck writer as "no host" and restore.
                if (++busyStreak >= 200u) { // ~5 s at the 25 ms busy retry cadence
                    busyStreak = 0;
                    rr = ReadResult::Unavailable;
                }
            } else {
                busyStreak = 0;
            }

            if (rr == ReadResult::Busy) {
                busyRetry = true;
            } else if (rr == ReadResult::Ok) {
                if (st.expectedTapHash != 0 && st.expectedTapHash != selfHash) {
                    // Retiring restores the stock taskbar and drops the global ready event, so it
                    // must not run when the site already asked this thread to stop (SetSite(nullptr)
                    // may have moved on to a successor site in the meantime).
                    if (WaitForSingleObject(args->stop, 0) == WAIT_OBJECT_0) break;
                    ComPtr<IVisualTreeService3> vtsToUnadvise;
                    ComPtr<IXamlDiagnostics> diagToRelease;
                    ComPtr<IUnknown> siteToRelease;
                    {
                        leapaper::SrwLockGuard lock(self->_mtx);
                        if (self->_detaching.load(std::memory_order_acquire)) break;
                        self->_retired.store(true, std::memory_order_release);
                        self->_retireInProgress = true;
                        self->_signalRetireRestored = true;
                        vtsToUnadvise = std::move(self->_vts);
                        diagToRelease = std::move(self->_xamlDiag);
                        siteToRelease = std::move(self->_site);
                    }
                    self->ResetReadyEventForSite();
                    self->CloseSharedState();
                    if (vtsToUnadvise) {
                        vtsToUnadvise->UnadviseVisualTreeChange(self);
                    }
                    diagToRelease.Reset();
                    siteToRelease.Reset();
                    // DispatchUpdate(kApplyDestroyOnly) restores overrides via
                    // CleanupThreadEntriesOnUiThread on each UI thread, destroys the dispatch
                    // window, and signals the restored event + releases the site claim once done.
                    self->DispatchUpdate(kApplyDestroyOnly);
                    break;
                }
                if (st.hostExiting != 0) {
                    if (!restoredAfterExit || st.sessionId != lastExitedSessionId) {
                        self->DispatchUpdate(kApplyRestoreAndAck, st.sessionId);
                        lastExitedSessionId = st.sessionId;
                    }
                    self->CloseSharedState();
                    if (hostProc) { CloseHandle(hostProc); hostProc = nullptr; }
                    hostHwnd = nullptr;
                    trackedPid = 0;
                    trackedSessionId = 0;
                    lastAppliedGen = 0;
                    pendingUiRetries = 0;
                    restoredAfterExit = true;
                } else {
                    restoredAfterExit = false;
                    lastExitedSessionId = 0;
                    if (st.hostPid != trackedPid || st.sessionId != trackedSessionId) {
                        if (hostProc) { CloseHandle(hostProc); hostProc = nullptr; }
                        if (st.hostPid != 0) {
                            hostProc = OpenProcess(SYNCHRONIZE, FALSE, st.hostPid);
                        }
                        hostHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(st.hostHwnd));
                        trackedPid = st.hostPid;
                        trackedSessionId = st.sessionId;
                        lastAppliedGen = 0;
                        pendingUiRetries = 0;
                    }
                    if (!hostProc && hostHwnd && !IsWindow(hostHwnd)) {
                        self->CloseSharedState();
                        self->DispatchUpdate(kApplyRestore);
                        restoredAfterExit = true;
                        hostHwnd = nullptr;
                        trackedPid = 0;
                        trackedSessionId = 0;
                        lastAppliedGen = 0;
                        pendingUiRetries = 0;
                    } else if (st.generation != lastAppliedGen) {
                        // On the Explorer UI thread, always read the latest setting. An older
                        // disable message must not restore stock after a rapid re-enable.
                        if (self->DispatchUpdate(kApplyNormal)) {
                            lastAppliedGen = st.generation;
                            pendingUiRetries = 0;
                        } else if (pendingUiRetries < 6u) {
                            // Newly registered UI windows also self-post kMsgApplyTapState; bound
                            // watcher retries so Explorer never spins if no taskbar islands exist.
                            ++pendingUiRetries;
                            pendingUiAttach = true;
                        }
                    }
                }
            } else if (rr == ReadResult::Unavailable && !restoredAfterExit) {
                self->CloseSharedState();
                self->DispatchUpdate(kApplyRestore);
                restoredAfterExit = true;
                if (hostProc) { CloseHandle(hostProc); hostProc = nullptr; }
                hostHwnd = nullptr;
                trackedPid = 0;
                trackedSessionId = 0;
                lastAppliedGen = 0;
                pendingUiRetries = 0;
            }

            HANDLE handles[4]{};
            DWORD count = 0;
            handles[count++] = args->stop;
            if (updateEvt) handles[count++] = updateEvt;
            if (legacyUpdateEvt) handles[count++] = legacyUpdateEvt;
            const DWORD hostIndex = count;
            if (hostProc) handles[count++] = hostProc;

            DWORD waitMs = (hostProc || (restoredAfterExit && updateEvt)) ? INFINITE : 10000u;
            if (busyRetry) {
                waitMs = 25u;
            } else if (pendingUiAttach) {
                static constexpr DWORD kUiRetryMs[6] = { 150u, 250u, 500u, 1000u, 2000u, 2000u };
                waitMs = kUiRetryMs[pendingUiRetries - 1u];
            }
            DWORD waitRes = WaitForMultipleObjects(count, handles, FALSE, waitMs);
            if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_FAILED) break;
            if (hostProc && waitRes == WAIT_OBJECT_0 + hostIndex) {
                leapaper::TapSharedState latest{};
                const bool superseded = self->ReadSharedState(latest) &&
                                        latest.hostExiting == 0 &&
                                        (latest.hostPid != trackedPid || latest.sessionId != trackedSessionId);
                CloseHandle(hostProc);
                hostProc = nullptr;
                hostHwnd = nullptr;
                trackedPid = 0;
                trackedSessionId = 0;
                lastAppliedGen = 0;
                pendingUiRetries = 0;
                if (!superseded) {
                    self->CloseSharedState();
                    self->DispatchUpdate(kApplyRestore);
                    restoredAfterExit = true;
                }
            }
        }
        } catch (...) {
            // Never unwind a C++ exception across a thread boundary inside explorer.exe.
        }

        if (hostProc) CloseHandle(hostProc);
        if (updateEvt) CloseHandle(updateEvt);
        if (legacyUpdateEvt) CloseHandle(legacyUpdateEvt);
        self->Release();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 0;
    }

    std::atomic<ULONG> _refs{ 1 };
    ComPtr<IUnknown> _site;
    ComPtr<IXamlDiagnostics> _xamlDiag;
    ComPtr<IVisualTreeService3> _vts;

    leapaper::SrwLock _mtx;
    SmallMap<DWORD, HWND> _uiWindows;
    SmallMap<InstanceHandle, InstanceHandle> _handleToKey;
    SmallMap<InstanceHandle, std::shared_ptr<FillEntry>> _fills;
    SmallMap<InstanceHandle, std::shared_ptr<StrokeEntry>> _strokes;
    SmallMap<InstanceHandle, std::shared_ptr<ThemeRootEntry>> _themeRoots;
    SmallMap<DWORD, PendingDrops> _pendingDrops;
    SmallMap<DWORD, std::shared_ptr<UiThreadFactories>> _uiFactories;
    SmallMap<DWORD, uint64_t> _lastLivenessSweepTick;
    SmallMap<DWORD, bool> _applyPending;

    leapaper::SrwLock _ipcMtx;
    HANDLE _ipcMap = nullptr;
    const void* _ipcView = nullptr;

    void ReleaseSiteClaim() {
        if (_ownsSiteClaim.exchange(false, std::memory_order_acq_rel)) {
            // Only clear the claim when it is still ours: a successor site may already own it.
            uintptr_t expectedOwner = reinterpret_cast<uintptr_t>(this);
            if (g_siteOwner.compare_exchange_strong(expectedOwner, 0, std::memory_order_acq_rel)) {
                g_initStarted.store(false, std::memory_order_release);
            }
        }
    }

    struct PendingRestoreAck {
        uint64_t session = 0;
        std::vector<HWND> windows;
    };

    SmallMap<InstanceHandle, HWND> _sourceIslandHwnds; // guarded by _mtx
    std::atomic<bool> _hasPendingSourceIslands{ false };
    std::vector<PendingRestoreAck> _pendingRestoreAcks; // guarded by _mtx
    std::vector<HWND> _pendingCleanupWindows;           // guarded by _mtx (shared by teardown & retire)
    bool _siteDetached = false;                         // guarded by _mtx
    bool _siteRetired = false;                          // guarded by _mtx
    bool _retireInProgress = false;                     // guarded by _mtx
    bool _signalRetireRestored = false;                 // guarded by _mtx
    bool _retireSignaled = false;                       // guarded by _mtx
    std::atomic<bool> _detaching{ false };
    std::atomic<bool> _retired{ false };
    std::atomic<bool> _ownsSiteClaim{ false };
    HANDLE _stopEvent = nullptr;
    HANDLE _watcherThread = nullptr;
};

class TapClassFactory final : public IClassFactory {
public:
    TapClassFactory() { ++g_moduleRefs; }
    ~TapClassFactory() { --g_moduleRefs; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++_refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --_refs;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        ComPtr<LeapaperTapSite> site;
        site.Attach(new (std::nothrow) LeapaperTapSite());
        if (!site) return E_OUTOFMEMORY;
        return site->QueryInterface(riid, ppv);
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) {
            ++g_moduleRefs;
        } else {
            LONG cur = g_moduleRefs.load(std::memory_order_acquire);
            while (cur > 0 && !g_moduleRefs.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
            }
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> _refs{ 1 };
};

struct DiagAttemptCtx {
    PFN_InitializeXamlDiagnosticsEx fn = nullptr;
    HMODULE xamlModRef = nullptr;
    wchar_t endpoint[48]{};
    wchar_t dllPath[1024]{};
    DWORD pid = 0;
    std::atomic<HRESULT> hr{ E_FAIL };
};

static DWORD WINAPI SingleAttemptThreadProc(LPVOID param) {
    std::unique_ptr<std::shared_ptr<DiagAttemptCtx>> holder(
        reinterpret_cast<std::shared_ptr<DiagAttemptCtx>*>(param));
    HMODULE modToFree = nullptr;
    if (holder && *holder) {
        auto& ctx = *holder;
        modToFree = ctx->xamlModRef;
        HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            ctx->hr.store(ctx->fn(ctx->endpoint, ctx->pid, nullptr, ctx->dllPath, leapaper::CLSID_LeapaperTaskbarTAP, nullptr));
        } catch (...) {
            ctx->hr.store(E_FAIL);
        }
        if (SUCCEEDED(coHr)) CoUninitialize();
    }
    g_inFlightDiagAttempts.fetch_sub(1, std::memory_order_acq_rel);
    if (modToFree) FreeLibrary(modToFree);
    return 0;
}

static DWORD WINAPI InitXamlDiagnosticsCoordinatorProc(LPVOID) {
    // Hash this build's file here, off Explorer's UI thread: otherwise the first caller is the
    // taskbar UI thread itself (AdviseVisualTreeChange replays the tree synchronously, and the
    // first dispatch window registration / ready signal needs the hash), i.e. a full file read
    // plus up to two 10 ms retry sleeps on the thread that draws the taskbar.
    GetSelfTapHash();
    wchar_t selfPath[1024]{};
    DWORD selfLen = GetModuleFileNameW(g_hInst, selfPath, ARRAYSIZE(selfPath));
    if (selfLen == 0 || selfLen >= ARRAYSIZE(selfPath)) {
        g_initStarted.store(false);
        return 0;
    }

    HMODULE xamlMod = GetModuleHandleW(L"Windows.UI.Xaml.dll");
    bool loadedXaml = false;
    if (!xamlMod) {
        xamlMod = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        loadedXaml = (xamlMod != nullptr);
    }
    if (!xamlMod) {
        g_initStarted.store(false);
        return 0;
    }

    // FARPROC -> void* -> typed pointer: the documented MSVC-compatible way to retype an export
    // without -Wcast-function-type noise.
    auto initDiag = reinterpret_cast<PFN_InitializeXamlDiagnosticsEx>(
        reinterpret_cast<void*>(GetProcAddress(xamlMod, "InitializeXamlDiagnosticsEx")));
    if (!initDiag) {
        if (loadedXaml) FreeLibrary(xamlMod);
        g_initStarted.store(false);
        return 0;
    }

    DWORD selfPid = GetCurrentProcessId();
    // If a detaching/retiring site still holds g_siteOwner while restoring on UI threads, wait
    // briefly for it to clear instead of mistaking the outgoing owner for an accepted new attach.
    for (int waitIdx = 0;
         waitIdx < 80 && !g_siteReady.load(std::memory_order_acquire) && g_siteOwner.load(std::memory_order_acquire) != 0;
         ++waitIdx) {
        Sleep(25u);
    }
    bool diagAccepted = false;
    try {
    for (int attempt = 1; attempt <= 12; ++attempt) {
        if (g_siteReady.load(std::memory_order_acquire)) {
            diagAccepted = true;
            break;
        }
        if (g_siteOwner.load(std::memory_order_acquire) != 0) break;
        if (g_inFlightDiagAttempts.load(std::memory_order_acquire) >= 2) break;
        auto ctx = std::make_shared<DiagAttemptCtx>();
        ctx->fn = initDiag;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(initDiag),
                &ctx->xamlModRef)) {
            break;
        }
        swprintf_s(ctx->endpoint, L"VisualDiagConnection%d", attempt);
        wcscpy_s(ctx->dllPath, selfPath);
        ctx->pid = selfPid;

        auto* threadArg = new (std::nothrow) std::shared_ptr<DiagAttemptCtx>(ctx);
        DWORD waitRes = WAIT_FAILED;
        HANDLE hAttempt = nullptr;
        if (threadArg) {
            g_inFlightDiagAttempts.fetch_add(1, std::memory_order_acq_rel);
            hAttempt = CreateThread(nullptr, 0, SingleAttemptThreadProc, threadArg, 0, nullptr);
            if (!hAttempt) {
                g_inFlightDiagAttempts.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
        if (hAttempt) {
            waitRes = WaitForSingleObject(hAttempt, 3000);
            CloseHandle(hAttempt);
        } else {
            if (ctx->xamlModRef) {
                FreeLibrary(ctx->xamlModRef);
                ctx->xamlModRef = nullptr;
            }
            delete threadArg;
        }
        if (SUCCEEDED(ctx->hr.load()) || g_siteReady.load(std::memory_order_acquire) || g_siteOwner.load(std::memory_order_acquire) != 0) {
            diagAccepted = true;
            break;
        }
        Sleep(waitRes == WAIT_OBJECT_0 ? 50u : 200u);
    }

    // InitializeXamlDiagnosticsEx queues SetSite asynchronously onto Explorer's XAML UI thread.
    // Wait for SetSite to complete before deciding whether initialization failed, so a second
    // coordinator never spawns while the first activation is still in flight.
    if (diagAccepted) {
        for (int waitIdx = 0; waitIdx < 120 && !g_siteReady.load(std::memory_order_acquire); ++waitIdx) {
            Sleep(25u);
        }
    }
    } catch (...) {
        // Never unwind a C++ exception across a thread boundary inside explorer.exe.
    }

    // Every spawned attempt thread holds its own GetModuleHandleExW ref on Windows.UI.Xaml.dll,
    // so releasing the coordinator's reference here is always balanced.
    if (loadedXaml) {
        FreeLibrary(xamlMod);
    }
    if (!g_siteReady.load(std::memory_order_acquire) && g_siteOwner.load(std::memory_order_acquire) == 0) {
        g_initStarted.store(false, std::memory_order_release);
    }
    return 0;
}

static void StartTapInitOnce() {
    if (g_siteReady.load(std::memory_order_acquire)) {
        if (!g_readyEventSignaled.load(std::memory_order_acquire)) {
            LeapaperTapSite::SignalReadyEvent();
        }
        return;
    }
    if (g_initStarted.load(std::memory_order_acquire) || g_initStarted.exchange(true)) return;
    HMODULE hPinned = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&StartTapInitOnce),
        &hPinned);
    if (HANDLE hThread = CreateThread(nullptr, 0, InitXamlDiagnosticsCoordinatorProc, nullptr, 0, nullptr)) {
        CloseHandle(hThread);
    } else {
        g_initStarted.store(false);
    }
}

} // namespace

extern "C" __declspec(dllexport) LRESULT CALLBACK LeapaperTapHookProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0) {
        StartTapInitOnce();
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (rclsid != leapaper::CLSID_LeapaperTaskbarTAP) {
        *ppv = nullptr;
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    *ppv = nullptr;
    ComPtr<TapClassFactory> factory;
    factory.Attach(new (std::nothrow) TapClassFactory());
    if (!factory) return E_OUTOFMEMORY;
    return factory->QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() {
    return g_moduleRefs.load() == 0 ? S_OK : S_FALSE;
}
