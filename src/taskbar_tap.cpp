#include "taskbar_tap_ipc.h"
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
#include <atomic>
#include <cwchar>
#include <mutex>
#include <unordered_map>
#include <memory>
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
std::atomic<bool> g_siteReady{ false };
std::atomic<uint64_t> g_selfTapHash{ 0 };
wchar_t g_dispatchWndClass[64]{};

static uint64_t GetSelfTapHash() {
    uint64_t h = g_selfTapHash.load(std::memory_order_acquire);
    if (h != 0) return h;
    wchar_t selfPath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(g_hInst, selfPath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        h = leapaper::ComputeFileFnv64(selfPath);
    }
    if (h == 0) h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_hInst)) | 1ULL;
    g_selfTapHash.store(h, std::memory_order_release);
    return h;
}

constexpr UINT kMsgApplyTapState   = WM_APP + 0x21;
constexpr UINT kMsgDestroyDispatch = WM_APP + 0x22;
constexpr UINT kMsgDrainDrops      = WM_APP + 0x23;

std::atomic<int> g_inFlightDiagAttempts{ 0 };

constexpr WPARAM kApplyNormal            = 0;
constexpr WPARAM kApplyRestore           = 1;
constexpr WPARAM kApplyRestoreAndAck     = 2;
constexpr WPARAM kApplyRestoreAndDestroy = 3;
constexpr WPARAM kApplyDestroyOnly       = 4;

using PFN_InitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

class HStringRef {
public:
    explicit HStringRef(const wchar_t* s) {
        if (s) WindowsCreateString(s, static_cast<UINT32>(wcslen(s)), &_h);
    }
    ~HStringRef() {
        if (_h) WindowsDeleteString(_h);
    }
    HSTRING Get() const { return _h; }
private:
    HSTRING _h = nullptr;
};

static bool IsDeadObjectHr(HRESULT hr) {
    return hr == RO_E_CLOSED ||
           hr == RPC_E_DISCONNECTED ||
           hr == HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE) ||
           hr == E_HANDLE;
}

// Per-STA-thread cached WinRT activation factories (released on the same UI thread in CleanupThreadEntriesOnUiThread)
struct UiThreadFactories {
    ComPtr<WUXM::IVisualTreeHelperStatics> vth;
    ComPtr<WUXH::IElementCompositionPreviewStatics> preview;
    ComPtr<WUXM::ISolidColorBrushFactory> solidBrushFactory;
    ComPtr<WF::IPropertyValueStatics> propVal;
    ComPtr<WUC::ICompositionEffectSourceParameterFactory> paramFactory;
    ComPtr<WUXS::IShapeStatics> shapeStatics;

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

static uint64_t TaskbarHwndFromIslandHwnd(HWND islandHwnd) {
    if (!islandHwnd || !IsWindow(islandHwnd)) return 0;
    HWND rootBar = GetAncestor(islandHwnd, GA_ROOT);
    if (!rootBar) rootBar = islandHwnd;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rootBar));
}

static uint64_t MonitorIdFromIslandHwnd(HWND islandHwnd) {
    if (!islandHwnd || !IsWindow(islandHwnd)) return 0;
    HWND rootBar = GetAncestor(islandHwnd, GA_ROOT);
    if (!rootBar) rootBar = islandHwnd;
    HMONITOR mon = MonitorFromWindow(rootBar, MONITOR_DEFAULTTONEAREST);
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon));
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

// Minimal Win2D-free Direct2D effect descriptor for Windows.UI.Composition
class D2DEffectNode final
    : public WGE::IGraphicsEffect
    , public WGE::IGraphicsEffectSource
    , public WGE::IGraphicsEffectD2D1Interop {
public:
    explicit D2DEffectNode(const GUID& effectId) : _effectId(effectId) {}

    void AddProperty(ComPtr<WF::IPropertyValue> val) { _props.push_back(std::move(val)); }
    void AddSource(ComPtr<WGE::IGraphicsEffectSource> src) { _sources.push_back(std::move(src)); }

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
        *count = static_cast<UINT>(_props.size());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(UINT index, WF::IPropertyValue** value) override {
        if (!value) return E_POINTER;
        if (index >= _props.size() || !_props[index]) {
            *value = nullptr;
            return E_BOUNDS;
        }
        *value = _props[index].Get();
        (*value)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSource(UINT index, WGE::IGraphicsEffectSource** source) override {
        if (!source) return E_POINTER;
        if (index >= _sources.size() || !_sources[index]) {
            *source = nullptr;
            return E_BOUNDS;
        }
        *source = _sources[index].Get();
        (*source)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSourceCount(UINT* count) override {
        if (!count) return E_POINTER;
        *count = static_cast<UINT>(_sources.size());
        return S_OK;
    }

private:
    std::atomic<ULONG> _refs{ 1 };
    GUID _effectId{};
    std::vector<ComPtr<WF::IPropertyValue>> _props;
    std::vector<ComPtr<WGE::IGraphicsEffectSource>> _sources;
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
    float arr[4] = { r, g, b, a };
    ComPtr<IInspectable> box;
    if (!pv || FAILED(pv->CreateSingleArray(4, arr, &box)) || !box) return nullptr;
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

static HRESULT SetElementChildBackdropVisual(WUX::IUIElement* hostUi, WUC::IVisual* visual, UiThreadFactories* factories = nullptr) {
    if (!hostUi) return E_INVALIDARG;
    if (factories) {
        auto* preview = factories->GetPreview();
        if (!preview) return E_FAIL;
        return preview->SetElementChildVisual(hostUi, visual);
    }
    HStringRef previewCls(RuntimeClass_Windows_UI_Xaml_Hosting_ElementCompositionPreview);
    ComPtr<WUXH::IElementCompositionPreviewStatics> preview;
    HRESULT hr = RoGetActivationFactory(previewCls.Get(), IID_PPV_ARGS(&preview));
    if (FAILED(hr) || !preview) return FAILED(hr) ? hr : E_FAIL;
    return preview->SetElementChildVisual(hostUi, visual);
}

enum class BackdropBrushKind {
    Blur,
    Acrylic
};

static ComPtr<WUC::ICompositionEffectFactory> CreateBackdropEffectFactory(
    WUC::ICompositor* compositor,
    BackdropBrushKind kind,
    bool isDarkTheme,
    UiThreadFactories& factories) {
    if (!compositor) return nullptr;
    auto* pv = factories.GetPropVal();
    if (!pv) return nullptr;

    auto* paramFactory = factories.GetParamFactory();
    if (!paramFactory) return nullptr;
    HStringRef paramName(L"backdrop");
    ComPtr<WUC::ICompositionEffectSourceParameter> srcParam;
    if (FAILED(paramFactory->Create(paramName.Get(), &srcParam)) || !srcParam) return nullptr;
    ComPtr<WGE::IGraphicsEffectSource> backdropSource;
    if (FAILED(srcParam.As(&backdropSource)) || !backdropSource) return nullptr;

    const bool isAcrylic = (kind == BackdropBrushKind::Acrylic);
    ComPtr<D2DEffectNode> blurNode;
    blurNode.Attach(new D2DEffectNode(CLSID_D2D1GaussianBlur));
    blurNode->AddProperty(MakeFloatProp(pv, isAcrylic ? 16.0f : 7.0f));
    blurNode->AddProperty(MakeUInt32Prop(pv, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED));
    blurNode->AddProperty(MakeUInt32Prop(pv, D2D1_BORDER_MODE_HARD));
    blurNode->AddSource(backdropSource);

    ComPtr<WGE::IGraphicsEffect> rootEffect;
    if (!isAcrylic) {
        blurNode.As(&rootEffect);
    } else {
        const float baseRgb = isDarkTheme ? (28.0f / 255.0f) : (243.0f / 255.0f);
        const float tintAlpha = isDarkTheme ? 0.36f : 0.42f;
        ComPtr<D2DEffectNode> floodNode;
        floodNode.Attach(new D2DEffectNode(CLSID_D2D1Flood));
        floodNode->AddProperty(MakeColor4Prop(pv, baseRgb, baseRgb, baseRgb, tintAlpha));

        ComPtr<D2DEffectNode> compositeNode;
        compositeNode.Attach(new D2DEffectNode(CLSID_D2D1Composite));
        compositeNode->AddProperty(MakeUInt32Prop(pv, D2D1_COMPOSITE_MODE_SOURCE_OVER));
        ComPtr<WGE::IGraphicsEffectSource> blurSrc, floodSrc;
        blurNode.As(&blurSrc);
        floodNode.As(&floodSrc);
        compositeNode->AddSource(blurSrc);
        compositeNode->AddSource(floodSrc);
        compositeNode.As(&rootEffect);
    }

    ComPtr<WUC::ICompositionEffectFactory> effectFactory;
    if (FAILED(compositor->CreateEffectFactory(rootEffect.Get(), &effectFactory)) || !effectFactory) return nullptr;
    return effectFactory;
}

static ComPtr<WUC::ICompositionBrush> CreateFreshBackdropBrush(
    WUC::ICompositor* compositor,
    WUC::ICompositionEffectFactory* factory,
    ComPtr<WUC::ICompositionBackdropBrush>* outBackdrop = nullptr) {
    if (!compositor || !factory) return nullptr;

    ComPtr<WUC::ICompositionBackdropBrush> bd;
    ComPtr<WUC::ICompositor3> comp3;
    if (SUCCEEDED(compositor->QueryInterface(IID_PPV_ARGS(&comp3))) && comp3) {
        comp3->CreateHostBackdropBrush(&bd);
    }
    if (!bd) {
        ComPtr<WUC::ICompositor2> comp2;
        if (SUCCEEDED(compositor->QueryInterface(IID_PPV_ARGS(&comp2))) && comp2) {
            comp2->CreateBackdropBrush(&bd);
        }
    }
    if (!bd) return nullptr;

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

static ComPtr<WUXM::IBrush> CreateXamlOpaqueBrush(UiThreadFactories& factories, bool isDarkTheme) {
    auto* factory = factories.GetSolidBrushFactory();
    if (!factory) return nullptr;
    const BYTE c = isDarkTheme ? 32 : 243;
    ABI::Windows::UI::Color col{ 255, c, c, c };
    ComPtr<WUXM::ISolidColorBrush> solid;
    if (FAILED(factory->CreateInstanceWithColor(col, &solid)) || !solid) return nullptr;
    ComPtr<WUXM::IBrush> out;
    solid.As(&out);
    return out;
}

static bool IsInsideHoverFlyout(WUX::IDependencyObject* obj, WUXM::IVisualTreeHelperStatics* vth) {
    if (!obj || !vth) return false;
    ComPtr<WUX::IDependencyObject> cur = obj;
    for (int depth = 0; depth < 16 && cur; ++depth) {
        ComPtr<WUX::IDependencyObject> parent;
        if (FAILED(vth->GetParent(cur.Get(), &parent)) || !parent) break;
        HSTRING hClass = nullptr;
        if (SUCCEEDED(parent->GetRuntimeClassName(&hClass)) && hClass) {
            const wchar_t* name = WindowsGetStringRawBuffer(hClass, nullptr);
            bool flyout = (name && wcsstr(name, L"HoverFlyout") != nullptr);
            WindowsDeleteString(hClass);
            if (flyout) return true;
        }
        cur = parent;
    }
    return false;
}

class LeapaperTapSite final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    LeapaperTapSite() { ++g_moduleRefs; }
    ~LeapaperTapSite() {
        g_siteReady.store(false);
        StopWatcher();
        CloseSharedState();
        DestroyUiWindows();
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
        if (!pUnkSite) {
            g_siteReady.store(false);
            g_initStarted.store(false);
            StopWatcher();
            CloseSharedState();
            // Release XAML STA objects on their owning UI threads via kMsgDestroyDispatch
            DestroyUiWindows();
            ComPtr<IVisualTreeService3> vtsToUnadvise;
            {
                std::lock_guard<std::mutex> lock(_mtx);
                _handleToKey.clear();
                vtsToUnadvise = std::move(_vts);
            }
            if (vtsToUnadvise) {
                vtsToUnadvise->UnadviseVisualTreeChange(this);
            }
            _xamlDiag.Reset();
            _site.Reset();
            return S_OK;
        }

        _site = pUnkSite;
        pUnkSite->QueryInterface(IID_PPV_ARGS(&_xamlDiag));
        ComPtr<IVisualTreeService3> localVts;
        if (SUCCEEDED(pUnkSite->QueryInterface(IID_PPV_ARGS(&localVts))) && localVts) {
            if (!_xamlDiag) localVts.As(&_xamlDiag);
            {
                std::lock_guard<std::mutex> lock(_mtx);
                _vts = localVts;
            }
            localVts->AdviseVisualTreeChange(this);
        }

        StartWatcher();
        g_siteReady.store(true);
        SignalReadyEvent();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) return E_POINTER;
        if (!_site) {
            *ppvSite = nullptr;
            return E_FAIL;
        }
        return _site->QueryInterface(riid, ppvSite);
    }

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation,
        VisualElement element,
        VisualMutationType mutationType) override {
        if (_retired.load(std::memory_order_acquire)) return S_OK;
        if (mutationType == Remove) {
            const DWORD curTid = GetCurrentThreadId();
            FillEntry localFill{};
            StrokeEntry localStroke{};
            ThemeRootEntry localRoot{};
            std::vector<HWND> notifyDropHwnds;
            {
                std::lock_guard<std::mutex> lock(_mtx);
                auto queueNotify = [&](DWORD ownerTid) {
                    auto uit = _uiWindows.find(ownerTid);
                    if (uit != _uiWindows.end() && uit->second && IsWindow(uit->second)) {
                        notifyDropHwnds.push_back(uit->second);
                    }
                };
                auto it = _handleToKey.find(element.Handle);
                if (it != _handleToKey.end()) {
                    const InstanceHandle targetKey = it->second;
                    if (auto f = _fills.find(targetKey); f != _fills.end()) {
                        if (f->second.uiThreadId == curTid || f->second.uiThreadId == 0) {
                            localFill = std::move(f->second);
                        } else {
                            DWORD ownerTid = f->second.uiThreadId;
                            _pendingDrops[ownerTid].fills.push_back(std::move(f->second));
                            queueNotify(ownerTid);
                        }
                        _fills.erase(f);
                    }
                    if (auto s = _strokes.find(targetKey); s != _strokes.end()) {
                        if (s->second.uiThreadId == curTid || s->second.uiThreadId == 0) {
                            localStroke = std::move(s->second);
                        } else {
                            DWORD ownerTid = s->second.uiThreadId;
                            _pendingDrops[ownerTid].strokes.push_back(std::move(s->second));
                            queueNotify(ownerTid);
                        }
                        _strokes.erase(s);
                    }
                    if (auto r = _themeRoots.find(targetKey); r != _themeRoots.end()) {
                        if (r->second.uiThreadId == curTid || r->second.uiThreadId == 0) {
                            localRoot = std::move(r->second);
                        } else {
                            DWORD ownerTid = r->second.uiThreadId;
                            _pendingDrops[ownerTid].roots.push_back(std::move(r->second));
                            queueNotify(ownerTid);
                        }
                        _themeRoots.erase(r);
                    }
                    for (auto hit = _handleToKey.begin(); hit != _handleToKey.end(); ) {
                        if (hit->second == targetKey) hit = _handleToKey.erase(hit);
                        else ++hit;
                    }
                }
            }
            // Release same-thread COM references outside _mtx using cached factories so ClearValue restores ThemeResource (P0-4)
            if (localFill.uiThreadId == curTid) {
                auto factories = GetUiFactoriesForCurrentThread();
                ResetFillResources(localFill, factories.get());
            }
            for (HWND h : notifyDropHwnds) {
                PostMessageW(h, kMsgDrainDrops, 0, 0);
            }
            return S_OK;
        }

        if (mutationType != Add || !_xamlDiag) return S_OK;

        // Fast-reject 99%+ of unrelated Explorer XAML churn (tooltips, badges, animations, text)
        // before invoking GetIInspectableFromHandle or RoGetActivationFactory.
        const bool interestingName = element.Name &&
            (wcscmp(element.Name, L"BackgroundFill") == 0 ||
             wcscmp(element.Name, L"BackgroundStroke") == 0);
        const bool interestingType = !element.Type ||
            wcsstr(element.Type, L"DesktopWindowXamlSource") != nullptr ||
            wcsstr(element.Type, L"TaskbarFrame") != nullptr ||
            wcsstr(element.Type, L"TaskbarBackground") != nullptr;
        if (!interestingName && !interestingType) return S_OK;

        ComPtr<IInspectable> insp;
        if (FAILED(_xamlDiag->GetIInspectableFromHandle(element.Handle, &insp)) || !insp) return S_OK;

        auto factories = GetUiFactoriesForCurrentThread();
        auto* vth = factories ? factories->GetVth() : nullptr;

        ComPtr<WUXH::IDesktopWindowXamlSource> xamlSource;
        if (SUCCEEDED(insp.As(&xamlSource)) && xamlSource) {
            HWND islandHwnd = nullptr;
            ComPtr<IDesktopWindowXamlSourceNative> nativeSource;
            if (SUCCEEDED(xamlSource.As(&nativeSource)) && nativeSource) {
                nativeSource->get_WindowHandle(&islandHwnd);
            }
            const uint64_t tbHwnd = TaskbarHwndFromIslandHwnd(islandHwnd);
            const uint64_t monId = MonitorIdFromIslandHwnd(islandHwnd);
            ComPtr<WUX::IUIElement> content;
            if (SUCCEEDED(xamlSource->get_Content(&content)) && content) {
                ComPtr<WUX::IDependencyObject> rootDep;
                if (SUCCEEDED(content.As(&rootDep)) && rootDep) {
                    RegisterThemeRoot(rootDep.Get(), element.Handle, islandHwnd, tbHwnd, monId);
                    WalkSubtree(rootDep.Get(), vth, 0, tbHwnd, monId);
                }
            }
            return S_OK;
        }

        ComPtr<WUX::IDependencyObject> depObj;
        if (SUCCEEDED(insp.As(&depObj)) && depObj) {
            TryRegisterElement(depObj.Get(), element.Handle, vth, 0, 0);
            if (element.Type && (wcsstr(element.Type, L"TaskbarFrame") != nullptr ||
                                 wcsstr(element.Type, L"TaskbarBackground") != nullptr)) {
                WalkSubtree(depObj.Get(), vth, 0, 0, 0);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) override {
        return S_OK;
    }

    void ApplyCurrentOnUiThread(DWORD tid, WPARAM mode) {
        const bool forceRestore = (mode != kApplyNormal);
        leapaper::TapSharedState st{};
        bool valid = !forceRestore && ReadSharedState(st);
        if (!valid || st.restoreAll || st.hostExiting || !st.enabled) {
            st.enabled = 0;
            st.style = leapaper::TAP_STYLE_NORMAL;
            st.showBorder = 1;
            st.restoreAll = 1;
        }

        std::vector<FillEntry> fillsCopy;
        std::vector<StrokeEntry> strokesCopy;
        std::vector<ThemeRootEntry> rootsCopy;
        {
            std::lock_guard<std::mutex> lock(_mtx);
            for (const auto& [h, entry] : _fills) {
                if (entry.uiThreadId == tid) fillsCopy.push_back(entry);
            }
            for (const auto& [h, entry] : _strokes) {
                if (entry.uiThreadId == tid) strokesCopy.push_back(entry);
            }
            for (const auto& [h, entry] : _themeRoots) {
                if (entry.uiThreadId == tid) rootsCopy.push_back(entry);
            }
        }

        auto factories = GetUiFactoriesForCurrentThread();
        if (!factories) return;

        // Refresh taskbarHwnd and HMONITOR from islandHwnd on forced/display updates to prevent drift
        std::unordered_map<InstanceHandle, uint64_t> rootMonitorMap;
        std::unordered_map<InstanceHandle, uint64_t> rootTaskbarMap;
        std::vector<InstanceHandle> deadRoots;
        for (auto& entry : rootsCopy) {
            if (entry.islandHwnd && (st.forceNonce != entry.lastForceNonce || entry.monitorId == 0 || entry.taskbarHwnd == 0)) {
                uint64_t refreshedTb = TaskbarHwndFromIslandHwnd(entry.islandHwnd);
                if (refreshedTb != 0) entry.taskbarHwnd = refreshedTb;
                uint64_t refreshedMon = MonitorIdFromIslandHwnd(entry.islandHwnd);
                if (refreshedMon != 0) entry.monitorId = refreshedMon;
            }
            if (entry.taskbarHwnd != 0) {
                rootTaskbarMap[entry.key] = entry.taskbarHwnd;
            }
            if (entry.monitorId != 0) {
                rootMonitorMap[entry.key] = entry.monitorId;
            }
            if (!ApplyThemeRootOnUiThread(entry, st)) {
                deadRoots.push_back(entry.key);
            }
        }

        std::vector<InstanceHandle> deadFills;
        for (auto& entry : fillsCopy) {
            if (entry.themeRootKey != 0) {
                if (auto tit = rootTaskbarMap.find(entry.themeRootKey); tit != rootTaskbarMap.end()) {
                    entry.taskbarHwnd = tit->second;
                }
                if (auto mit = rootMonitorMap.find(entry.themeRootKey); mit != rootMonitorMap.end()) {
                    entry.monitorId = mit->second;
                }
            }
            if (!ApplyFillOnUiThread(entry, st, *factories)) {
                deadFills.push_back(entry.key);
            }
        }

        std::vector<InstanceHandle> deadStrokes;
        for (auto& entry : strokesCopy) {
            if (entry.themeRootKey != 0) {
                if (auto tit = rootTaskbarMap.find(entry.themeRootKey); tit != rootTaskbarMap.end()) {
                    entry.taskbarHwnd = tit->second;
                }
                if (auto mit = rootMonitorMap.find(entry.themeRootKey); mit != rootMonitorMap.end()) {
                    entry.monitorId = mit->second;
                }
            }
            if (!ApplyStrokeOnUiThread(entry, st)) {
                deadStrokes.push_back(entry.key);
            }
        }

        // Move erased entries out of maps under _mtx and release COM references AFTER unlocking (Sec 5 P1)
        std::vector<ThemeRootEntry> droppedDeadRoots;
        std::vector<FillEntry> droppedDeadFills;
        std::vector<StrokeEntry> droppedDeadStrokes;
        if (!rootsCopy.empty() || !fillsCopy.empty() || !strokesCopy.empty() ||
            !deadRoots.empty() || !deadFills.empty() || !deadStrokes.empty()) {
            std::lock_guard<std::mutex> lock(_mtx);
            for (const auto& updated : rootsCopy) {
                auto it = _themeRoots.find(updated.key);
                if (it != _themeRoots.end()) {
                    it->second.taskbarHwnd    = updated.taskbarHwnd;
                    it->second.monitorId      = updated.monitorId;
                    it->second.lastForceNonce = updated.lastForceNonce;
                }
            }
            for (const auto& updated : fillsCopy) {
                auto it = _fills.find(updated.key);
                if (it != _fills.end()) {
                    // Partial field writeback avoids clobbering concurrent hostUi/fillUi updates (BUG-13)
                    it->second.taskbarHwnd          = updated.taskbarHwnd;
                    it->second.monitorId            = updated.monitorId;
                    it->second.staleHostUi          = updated.staleHostUi;
                    it->second.fillShape            = updated.fillShape;
                    it->second.originalFill         = updated.originalFill;
                    it->second.xamlOpaqueBrush      = updated.xamlOpaqueBrush;
                    it->second.fillOverridden       = updated.fillOverridden;
                    it->second.spriteAttached       = updated.spriteAttached;
                    it->second.compositor           = updated.compositor;
                    it->second.sprite               = updated.sprite;
                    it->second.spriteVisual         = updated.spriteVisual;
                    it->second.activeEffectBrush    = updated.activeEffectBrush;
                    it->second.activeBackdropBrush  = updated.activeBackdropBrush;
                    it->second.cachedBlurFactory    = updated.cachedBlurFactory;
                    it->second.cachedAcrylicFactory = updated.cachedAcrylicFactory;
                    it->second.lastAppliedStyle     = updated.lastAppliedStyle;
                    it->second.lastForceNonce       = updated.lastForceNonce;
                    it->second.lastIsDark           = updated.lastIsDark;
                }
            }
            for (const auto& updated : strokesCopy) {
                auto it = _strokes.find(updated.key);
                if (it != _strokes.end()) {
                    it->second.taskbarHwnd    = updated.taskbarHwnd;
                    it->second.monitorId      = updated.monitorId;
                    it->second.lastWantShow   = updated.lastWantShow;
                    it->second.lastForceNonce = updated.lastForceNonce;
                }
            }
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
            if (!deadRoots.empty() || !deadFills.empty() || !deadStrokes.empty()) {
                for (auto it = _handleToKey.begin(); it != _handleToKey.end(); ) {
                    const InstanceHandle k = it->second;
                    if (_fills.find(k) == _fills.end() &&
                        _strokes.find(k) == _strokes.end() &&
                        _themeRoots.find(k) == _themeRoots.end()) {
                        it = _handleToKey.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        for (auto& f : droppedDeadFills) ResetFillResources(f, factories.get());

        if (mode == kApplyRestoreAndAck) {
            if (_pendingRestoreAcks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                SignalRestoredEvent();
            }
        }
    }

    static void SignalReadyEvent() {
        wchar_t evtName[128]{};
        leapaper::FormatTapReadyEventName(GetSelfTapHash(), GetCurrentProcessId(), evtName, 128);
        if (HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, evtName)) {
            SetEvent(ready);
            CloseHandle(ready);
        }
    }

    static void ResetReadyEvent() {
        wchar_t evtName[128]{};
        leapaper::FormatTapReadyEventName(GetSelfTapHash(), GetCurrentProcessId(), evtName, 128);
        if (HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, evtName)) {
            ResetEvent(ready);
            CloseHandle(ready);
        }
    }

    static void SignalRestoredEvent() {
        if (HANDLE restored = OpenEventW(EVENT_MODIFY_STATE, FALSE, leapaper::kTapRestoredEvtName)) {
            SetEvent(restored);
            CloseHandle(restored);
        }
    }

private:
    // Persistent SpriteVisual + cached D2D EffectFactory per taskbar element:
    // Zero D2D shader recompilation on style switches, with fresh BackdropBrush binding to prevent stale DWM composition!
    struct FillEntry {
        InstanceHandle key = 0;
        InstanceHandle themeRootKey = 0;
        uint64_t taskbarHwnd = 0;
        uint64_t monitorId = 0;
        ComPtr<WUX::IUIElement> fillUi;
        ComPtr<WUX::IUIElement> hostUi;
        ComPtr<WUX::IUIElement> staleHostUi;
        ComPtr<WUXS::IShape> fillShape;
        ComPtr<WUXM::IBrush> originalFill;
        ComPtr<WUXM::IBrush> xamlOpaqueBrush;
        bool fillOverridden = false;
        bool spriteAttached = false;
        ComPtr<WUC::ICompositor> compositor;
        ComPtr<WUC::ISpriteVisual> sprite;
        ComPtr<WUC::IVisual> spriteVisual;
        ComPtr<WUC::ICompositionBrush> activeEffectBrush;
        ComPtr<WUC::ICompositionBackdropBrush> activeBackdropBrush;
        ComPtr<WUC::ICompositionEffectFactory> cachedBlurFactory;
        ComPtr<WUC::ICompositionEffectFactory> cachedAcrylicFactory;
        DWORD uiThreadId = 0;
        uint32_t lastAppliedStyle = UINT32_MAX;
        uint32_t lastForceNonce = 0;
        int lastIsDark = -1;
    };

    struct StrokeEntry {
        InstanceHandle key = 0;
        InstanceHandle themeRootKey = 0;
        uint64_t taskbarHwnd = 0;
        uint64_t monitorId = 0;
        ComPtr<WUX::IUIElement> ui;
        DWORD uiThreadId = 0;
        int lastWantShow = -1;
        uint32_t lastForceNonce = 0;
    };

    struct ThemeRootEntry {
        InstanceHandle key = 0;
        HWND islandHwnd = nullptr;
        uint64_t taskbarHwnd = 0;
        uint64_t monitorId = 0;
        ComPtr<WUX::IFrameworkElement2> fe2;
        DWORD uiThreadId = 0;
        uint32_t lastForceNonce = 0;
    };

    struct PendingDrops {
        std::vector<FillEntry> fills;
        std::vector<StrokeEntry> strokes;
        std::vector<ThemeRootEntry> roots;
    };

    std::shared_ptr<UiThreadFactories> GetUiFactoriesForCurrentThread() {
        const DWORD tid = GetCurrentThreadId();
        std::lock_guard<std::mutex> lock(_mtx);
        auto& ptr = _uiFactories[tid];
        if (!ptr) ptr = std::make_shared<UiThreadFactories>();
        return ptr;
    }

    void DrainPendingDropsOnUiThread(DWORD tid) {
        PendingDrops drops{};
        {
            std::lock_guard<std::mutex> lock(_mtx);
            auto it = _pendingDrops.find(tid);
            if (it == _pendingDrops.end()) return;
            drops = std::move(it->second);
            _pendingDrops.erase(it);
        }
        auto factories = GetUiFactoriesForCurrentThread();
        for (auto& f : drops.fills) ResetFillResources(f, factories.get());
    }

    void CleanupThreadEntriesOnUiThread(DWORD tid) {
        std::vector<FillEntry> fillsToDrop;
        std::vector<StrokeEntry> strokesToDrop;
        std::vector<ThemeRootEntry> rootsToDrop;
        PendingDrops pendingDrops{};
        std::shared_ptr<UiThreadFactories> factoriesToDrop;
        {
            std::lock_guard<std::mutex> lock(_mtx);
            for (auto it = _fills.begin(); it != _fills.end(); ) {
                if (it->second.uiThreadId == tid) {
                    fillsToDrop.push_back(std::move(it->second));
                    it = _fills.erase(it);
                } else ++it;
            }
            for (auto it = _strokes.begin(); it != _strokes.end(); ) {
                if (it->second.uiThreadId == tid) {
                    strokesToDrop.push_back(std::move(it->second));
                    it = _strokes.erase(it);
                } else ++it;
            }
            for (auto it = _themeRoots.begin(); it != _themeRoots.end(); ) {
                if (it->second.uiThreadId == tid) {
                    rootsToDrop.push_back(std::move(it->second));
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
            for (auto hit = _handleToKey.begin(); hit != _handleToKey.end(); ) {
                const InstanceHandle k = hit->second;
                if (_fills.find(k) == _fills.end() &&
                    _strokes.find(k) == _strokes.end() &&
                    _themeRoots.find(k) == _themeRoots.end()) {
                    hit = _handleToKey.erase(hit);
                } else {
                    ++hit;
                }
            }
        }
        for (auto& f : fillsToDrop) ResetFillResources(f, factoriesToDrop.get());
        for (auto& f : pendingDrops.fills) ResetFillResources(f, factoriesToDrop.get());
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
        if (msg == kMsgApplyTapState) {
            if (site) {
                const DWORD tid = GetCurrentThreadId();
                if (wParam == kApplyDestroyOnly) {
                    site->CleanupThreadEntriesOnUiThread(tid);
                    if (site->_pendingRestoreAcks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        SignalRestoredEvent();
                    }
                    DestroyWindow(hwnd);
                } else if (wParam == kApplyRestoreAndDestroy) {
                    site->ApplyCurrentOnUiThread(tid, kApplyRestore);
                    site->CleanupThreadEntriesOnUiThread(tid);
                    DestroyWindow(hwnd);
                    if (site->_pendingRestoreAcks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        SignalRestoredEvent();
                    }
                } else {
                    site->ApplyCurrentOnUiThread(tid, wParam);
                }
            }
            return 0;
        }
        if (msg == kMsgDrainDrops) {
            if (site) site->DrainPendingDropsOnUiThread(GetCurrentThreadId());
            return 0;
        }
        if (msg == kMsgDestroyDispatch) {
            if (site) site->CleanupThreadEntriesOnUiThread(GetCurrentThreadId());
            DestroyWindow(hwnd);
            return 0;
        }
        if (msg == WM_NCDESTROY) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (site) site->Release();
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static void EnsureDispatchClassRegistered() {
        static std::once_flag s_once;
        std::call_once(s_once, []() {
            swprintf_s(g_dispatchWndClass, 64, L"LeapaperTapUiDispatch_%016llx",
                       static_cast<unsigned long long>(GetSelfTapHash()));
            WNDCLASSW wc{};
            wc.lpfnWndProc = UiDispatchWndProc;
            wc.hInstance = g_hInst;
            wc.lpszClassName = g_dispatchWndClass;
            RegisterClassW(&wc);
        });
    }

    HWND EnsureUiWindowForCurrentThread() {
        if (_retired.load(std::memory_order_acquire)) return nullptr;
        const DWORD tid = GetCurrentThreadId();
        {
            std::lock_guard<std::mutex> lock(_mtx);
            auto it = _uiWindows.find(tid);
            if (it != _uiWindows.end() && IsWindow(it->second)) return it->second;
        }
        EnsureDispatchClassRegistered();
        HWND hwnd = CreateWindowExW(
            0, g_dispatchWndClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hInst, this);
        if (hwnd) {
            std::lock_guard<std::mutex> lock(_mtx);
            _uiWindows[tid] = hwnd;
        }
        return hwnd;
    }

    void DestroyUiWindows() {
        std::vector<HWND> hwnds;
        {
            std::lock_guard<std::mutex> lock(_mtx);
            for (auto& [tid, hwnd] : _uiWindows) {
                if (hwnd && IsWindow(hwnd)) hwnds.push_back(hwnd);
            }
            _uiWindows.clear();
        }
        for (HWND h : hwnds) {
            PostMessageW(h, kMsgDestroyDispatch, 0, 0);
        }
    }

    void WalkSubtree(WUX::IDependencyObject* node, WUXM::IVisualTreeHelperStatics* vth, int depth,
                     uint64_t taskbarHwnd, uint64_t monitorId) {
        if (!node || !vth || depth > 12) return;
        TryRegisterElement(node, 0, vth, taskbarHwnd, monitorId);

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
                                     HWND islandHwnd = nullptr, uint64_t taskbarHwnd = 0, uint64_t monitorId = 0) {
        if (!depObj) return 0;
        ComPtr<WUX::IFrameworkElement2> fe2;
        if (FAILED(depObj->QueryInterface(IID_PPV_ARGS(&fe2))) || !fe2) return 0;

        HWND uiHwnd = EnsureUiWindowForCurrentThread();
        const DWORD tid = GetCurrentThreadId();

        ComPtr<IUnknown> unk;
        depObj->QueryInterface(IID_PPV_ARGS(&unk));
        InstanceHandle key = unk ? reinterpret_cast<InstanceHandle>(unk.Get()) : diagHandle;
        if (key == 0) return 0;

        {
            std::lock_guard<std::mutex> lock(_mtx);
            if (diagHandle != 0) {
                _handleToKey[diagHandle] = key;
            }
            auto it = _themeRoots.find(key);
            if (it == _themeRoots.end()) {
                ThemeRootEntry entry{};
                entry.key = key;
                entry.islandHwnd = islandHwnd;
                entry.taskbarHwnd = taskbarHwnd;
                entry.monitorId = monitorId;
                entry.fe2 = fe2;
                entry.uiThreadId = tid;
                _themeRoots[key] = std::move(entry);
            } else {
                it->second.uiThreadId = tid;
                if (islandHwnd) it->second.islandHwnd = islandHwnd;
                if (taskbarHwnd != 0) it->second.taskbarHwnd = taskbarHwnd;
                if (monitorId != 0) it->second.monitorId = monitorId;
            }
            if (taskbarHwnd != 0 || monitorId != 0) {
                for (auto& [fk, f] : _fills) {
                    if (f.themeRootKey == key) {
                        if (taskbarHwnd != 0 && f.taskbarHwnd == 0) f.taskbarHwnd = taskbarHwnd;
                        if (monitorId != 0 && f.monitorId == 0) f.monitorId = monitorId;
                    }
                }
                for (auto& [sk, s] : _strokes) {
                    if (s.themeRootKey == key) {
                        if (taskbarHwnd != 0 && s.taskbarHwnd == 0) s.taskbarHwnd = taskbarHwnd;
                        if (monitorId != 0 && s.monitorId == 0) s.monitorId = monitorId;
                    }
                }
            }
        }
        // Defer XAML mutations out of OnVisualTreeChange callback to prevent layout re-entrancy (BUG-02)
        if (uiHwnd) {
            PostMessageW(uiHwnd, kMsgApplyTapState, kApplyNormal, 0);
        }
        return key;
    }

    void TryRegisterElement(WUX::IDependencyObject* depObj, InstanceHandle diagHandle,
                            WUXM::IVisualTreeHelperStatics* vth, uint64_t taskbarHwnd, uint64_t monitorId) {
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
        if (IsInsideHoverFlyout(depObj, vth)) return;

        ComPtr<WUX::IUIElement> ui;
        if (FAILED(depObj->QueryInterface(IID_PPV_ARGS(&ui))) || !ui) return;

        HWND uiHwnd = EnsureUiWindowForCurrentThread();
        const DWORD tid = GetCurrentThreadId();

        ComPtr<IUnknown> unk;
        depObj->QueryInterface(IID_PPV_ARGS(&unk));
        InstanceHandle key = unk ? reinterpret_cast<InstanceHandle>(unk.Get()) : diagHandle;
        if (key == 0) return;

        // Walk up to highest FrameworkElement2 ancestor to associate with ThemeRoot, taskbarHwnd & HMONITOR
        InstanceHandle rootKey = 0;
        ComPtr<WUX::IUIElement> parentUi;
        if (vth) {
            ComPtr<WUX::IDependencyObject> parentDep;
            if (isFill && SUCCEEDED(vth->GetParent(depObj, &parentDep)) && parentDep) {
                parentDep.As(&parentUi);
            }
            ComPtr<WUX::IDependencyObject> cur = depObj;
            ComPtr<WUX::IDependencyObject> topRoot;
            for (int depth = 0; depth < 32 && cur; ++depth) {
                ComPtr<WUX::IDependencyObject> up;
                if (FAILED(vth->GetParent(cur.Get(), &up)) || !up) break;
                ComPtr<WUX::IFrameworkElement2> fe2Check;
                if (SUCCEEDED(up.As(&fe2Check)) && fe2Check) {
                    topRoot = up;
                }
                cur = up;
            }
            if (topRoot) {
                rootKey = RegisterThemeRoot(topRoot.Get(), 0, nullptr, taskbarHwnd, monitorId);
            }
        }

        if (isFill) {
            {
                std::lock_guard<std::mutex> lock(_mtx);
                if (diagHandle != 0) {
                    _handleToKey[diagHandle] = key;
                }
                uint64_t resolvedTb = taskbarHwnd;
                uint64_t resolvedMon = monitorId;
                if ((resolvedTb == 0 || resolvedMon == 0) && rootKey != 0) {
                    if (auto rit = _themeRoots.find(rootKey); rit != _themeRoots.end()) {
                        if (resolvedTb == 0) resolvedTb = rit->second.taskbarHwnd;
                        if (resolvedMon == 0) resolvedMon = rit->second.monitorId;
                    }
                }
                auto it = _fills.find(key);
                if (it == _fills.end()) {
                    FillEntry entry{};
                    entry.key = key;
                    entry.themeRootKey = rootKey;
                    entry.taskbarHwnd = resolvedTb;
                    entry.monitorId = resolvedMon;
                    entry.fillUi = ui;
                    entry.hostUi = parentUi ? parentUi : ui;
                    entry.uiThreadId = tid;
                    _fills[key] = std::move(entry);
                } else {
                    it->second.uiThreadId = tid;
                    if (rootKey != 0) it->second.themeRootKey = rootKey;
                    if (resolvedTb != 0) it->second.taskbarHwnd = resolvedTb;
                    if (resolvedMon != 0) it->second.monitorId = resolvedMon;
                    if (parentUi && parentUi.Get() != it->second.hostUi.Get()) {
                        // Record old hostUi so ApplyFillOnUiThread detaches any orphan SpriteVisual cleanly
                        if (it->second.spriteAttached && it->second.hostUi && !it->second.staleHostUi) {
                            it->second.staleHostUi = it->second.hostUi;
                        }
                        it->second.hostUi = parentUi;
                        it->second.spriteAttached = false;
                    }
                }
            }
            if (uiHwnd) {
                PostMessageW(uiHwnd, kMsgApplyTapState, kApplyNormal, 0);
            }
            SignalReadyEvent();
        } else if (isStroke) {
            {
                std::lock_guard<std::mutex> lock(_mtx);
                if (diagHandle != 0) {
                    _handleToKey[diagHandle] = key;
                }
                uint64_t resolvedTb = taskbarHwnd;
                uint64_t resolvedMon = monitorId;
                if ((resolvedTb == 0 || resolvedMon == 0) && rootKey != 0) {
                    if (auto rit = _themeRoots.find(rootKey); rit != _themeRoots.end()) {
                        if (resolvedTb == 0) resolvedTb = rit->second.taskbarHwnd;
                        if (resolvedMon == 0) resolvedMon = rit->second.monitorId;
                    }
                }
                auto it = _strokes.find(key);
                if (it == _strokes.end()) {
                    StrokeEntry entry{};
                    entry.key = key;
                    entry.themeRootKey = rootKey;
                    entry.taskbarHwnd = resolvedTb;
                    entry.monitorId = resolvedMon;
                    entry.ui = ui;
                    entry.uiThreadId = tid;
                    _strokes[key] = std::move(entry);
                } else {
                    it->second.uiThreadId = tid;
                    if (rootKey != 0) it->second.themeRootKey = rootKey;
                    if (resolvedTb != 0) it->second.taskbarHwnd = resolvedTb;
                    if (resolvedMon != 0) it->second.monitorId = resolvedMon;
                }
            }
            if (uiHwnd) {
                PostMessageW(uiHwnd, kMsgApplyTapState, kApplyNormal, 0);
            }
        }
    }

    void CloseSharedState() {
        std::lock_guard<std::mutex> lock(_ipcMtx);
        if (_ipcView) { UnmapViewOfFile(_ipcView); _ipcView = nullptr; }
        if (_ipcMap)  { CloseHandle(_ipcMap);      _ipcMap = nullptr; }
    }

    enum class ReadResult { Ok, Busy, Unavailable };

    ReadResult ReadSharedStateEx(leapaper::TapSharedState& out) {
        std::lock_guard<std::mutex> lock(_ipcMtx);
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
            // seq_cst prevents prior payload loads from reordering after the second generation load on ARM64 (P0-3)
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

    static void DetachSpriteFromHost(FillEntry& entry, UiThreadFactories* factories = nullptr) {
        if (entry.staleHostUi) {
            SetElementChildBackdropVisual(entry.staleHostUi.Get(), nullptr, factories);
            entry.staleHostUi.Reset();
        }
        if (entry.sprite) {
            entry.sprite->put_Brush(nullptr);
        }
        if (entry.spriteVisual) {
            entry.spriteVisual->put_IsVisible(FALSE);
        }
        if (entry.spriteAttached && entry.hostUi) {
            SetElementChildBackdropVisual(entry.hostUi.Get(), nullptr, factories);
            entry.spriteAttached = false;
        }
    }

    static void DetachAndReleaseSprite(FillEntry& entry, UiThreadFactories* factories = nullptr) {
        DetachSpriteFromHost(entry, factories);
        CloseAndResetComPtr(entry.activeEffectBrush);
        CloseAndResetComPtr(entry.activeBackdropBrush);
        CloseAndResetComPtr(entry.spriteVisual);
        CloseAndResetComPtr(entry.sprite);
    }

    static void RestoreOriginalShapeFill(FillEntry& entry, UiThreadFactories* factories = nullptr) {
        if (!entry.fillOverridden) return;
        if (factories && entry.fillUi) {
            if (auto* shapeStatics = factories->GetShapeStatics()) {
                ComPtr<WUX::IDependencyProperty> fillProp;
                ComPtr<WUX::IDependencyObject> depObj;
                if (SUCCEEDED(shapeStatics->get_FillProperty(&fillProp)) && fillProp &&
                    SUCCEEDED(entry.fillUi.As(&depObj)) && depObj) {
                    depObj->ClearValue(fillProp.Get());
                }
            }
        }
        if (entry.fillShape) {
            ComPtr<WUXM::IBrush> curFill;
            entry.fillShape->get_Fill(&curFill);
            if (!curFill && entry.originalFill) {
                entry.fillShape->put_Fill(entry.originalFill.Get());
            }
        }
        entry.fillOverridden = false;
    }

    static void ResetFillResources(FillEntry& entry, UiThreadFactories* factories = nullptr) {
        DetachAndReleaseSprite(entry, factories);
        RestoreOriginalShapeFill(entry, factories);
        entry.cachedBlurFactory.Reset();
        entry.cachedAcrylicFactory.Reset();
        entry.xamlOpaqueBrush.Reset();
        entry.compositor.Reset();
        entry.lastAppliedStyle = UINT32_MAX;
        entry.lastForceNonce = 0;
        entry.lastIsDark = -1;
    }

    static bool ApplyThemeRootOnUiThread(ThemeRootEntry& entry, const leapaper::TapSharedState& st) {
        if (!entry.fe2) return false;
        // Do not flip RequestedTheme (BUG-07): mutating RequestedTheme reloads the XAML theme tree and breaks
        // Explorer's native brushes when switching back to System Default. Perform a read-only liveness check only.
        WUX::ElementTheme curTheme = WUX::ElementTheme_Default;
        HRESULT hr = entry.fe2->get_RequestedTheme(&curTheme);
        if (SUCCEEDED(hr)) {
            entry.lastForceNonce = st.forceNonce;
        }
        return !IsDeadObjectHr(hr);
    }

    static bool EnsureAttachedSprite(FillEntry& entry, UiThreadFactories& factories) {
        if (entry.staleHostUi) {
            SetElementChildBackdropVisual(entry.staleHostUi.Get(), nullptr, &factories);
            entry.staleHostUi.Reset();
        }
        if (!entry.compositor) {
            entry.compositor = GetCompositorForElement(entry.hostUi.Get(), factories);
            if (!entry.compositor) return false;
        }
        if (!entry.sprite || !entry.spriteVisual) {
            ComPtr<WUC::ISpriteVisual> newSprite;
            ComPtr<WUC::IVisual> newVisual;
            if (FAILED(entry.compositor->CreateSpriteVisual(&newSprite)) || !newSprite ||
                FAILED(newSprite.As(&newVisual)) || !newVisual) {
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
            if (FAILED(SetElementChildBackdropVisual(entry.hostUi.Get(), entry.spriteVisual.Get(), &factories))) {
                return false;
            }
            entry.spriteAttached = true;
        }
        return true;
    }

    static bool ApplyFillOnUiThread(FillEntry& entry, const leapaper::TapSharedState& st, UiThreadFactories& factories) {
        if (!entry.fillUi || !entry.hostUi) return false;

        if (!entry.fillShape) {
            if (SUCCEEDED(entry.fillUi.As(&entry.fillShape)) && entry.fillShape) {
                entry.fillShape->get_Fill(&entry.originalFill);
            }
        }

        uint32_t effStyle = leapaper::TAP_STYLE_NORMAL;
        uint32_t effBorder = 1;
        ResolveMonitorAppearance(st, entry.taskbarHwnd, entry.monitorId, effStyle, effBorder);

        const bool forced = (st.forceNonce != entry.lastForceNonce);
        const bool themeChanged = (entry.lastIsDark != static_cast<int>(st.isDarkTheme));
        if (!forced && !themeChanged && !st.hostExiting && !st.restoreAll && entry.lastAppliedStyle == effStyle) {
            if (effStyle == leapaper::TAP_STYLE_NORMAL ||
                effStyle == leapaper::TAP_STYLE_CLEAR ||
                effStyle == leapaper::TAP_STYLE_OPAQUE ||
                (entry.sprite && entry.spriteAttached)) {
                return true;
            }
        }

        if (effStyle == leapaper::TAP_STYLE_NORMAL) {
            DetachAndReleaseSprite(entry, &factories);
            RestoreOriginalShapeFill(entry, &factories);
            if (!st.enabled || st.restoreAll || st.hostExiting) {
                ResetFillResources(entry, &factories);
            }
            entry.fillUi->put_Visibility(WUX::Visibility_Visible);
            HRESULT hr = entry.fillUi->put_Opacity(1.0);
            if (SUCCEEDED(hr) && st.enabled && !st.restoreAll && !st.hostExiting) {
                entry.lastAppliedStyle = effStyle;
                entry.lastForceNonce = st.forceNonce;
                entry.lastIsDark = static_cast<int>(st.isDarkTheme);
            }
            return !IsDeadObjectHr(hr);
        }

        if (effStyle == leapaper::TAP_STYLE_CLEAR) {
            DetachAndReleaseSprite(entry, &factories);
            RestoreOriginalShapeFill(entry, &factories);
            // Keep Visibility_Visible with Opacity=0.0 so Win11 XamlCompositionBrushBase never disconnects (BUG-03)
            HRESULT hrVis = entry.fillUi->put_Visibility(WUX::Visibility_Visible);
            HRESULT hrOp  = entry.fillUi->put_Opacity(0.0);
            if (SUCCEEDED(hrVis) && SUCCEEDED(hrOp)) {
                entry.lastAppliedStyle = effStyle;
                entry.lastForceNonce = st.forceNonce;
                entry.lastIsDark = static_cast<int>(st.isDarkTheme);
            }
            return !IsDeadObjectHr(hrVis) && !IsDeadObjectHr(hrOp);
        }

        if (effStyle == leapaper::TAP_STYLE_OPAQUE) {
            DetachAndReleaseSprite(entry, &factories);
            const bool isDark = (st.isDarkTheme != 0);
            if (entry.fillShape) {
                if (!entry.xamlOpaqueBrush || themeChanged) {
                    entry.xamlOpaqueBrush = CreateXamlOpaqueBrush(factories, isDark);
                }
                if (entry.xamlOpaqueBrush) {
                    HRESULT hrFill = entry.fillShape->put_Fill(entry.xamlOpaqueBrush.Get());
                    HRESULT hrVis  = entry.fillUi->put_Visibility(WUX::Visibility_Visible);
                    HRESULT hrOp   = entry.fillUi->put_Opacity(1.0);
                    if (SUCCEEDED(hrFill) && SUCCEEDED(hrVis) && SUCCEEDED(hrOp)) {
                        entry.fillOverridden = true;
                        entry.lastAppliedStyle = effStyle;
                        entry.lastForceNonce = st.forceNonce;
                        entry.lastIsDark = static_cast<int>(st.isDarkTheme);
                        return true;
                    }
                    return !IsDeadObjectHr(hrFill) && !IsDeadObjectHr(hrOp);
                }
            }
            if (EnsureAttachedSprite(entry, factories) && entry.compositor) {
                ComPtr<WUC::ICompositionColorBrush> cb;
                const BYTE c = isDark ? 32 : 243;
                ABI::Windows::UI::Color col{ 255, c, c, c };
                if (SUCCEEDED(entry.compositor->CreateColorBrushWithColor(col, &cb)) && cb) {
                    ComPtr<WUC::ICompositionBrush> brush;
                    if (SUCCEEDED(cb.As(&brush))) {
                        entry.sprite->put_Brush(brush.Get());
                        entry.spriteVisual->put_IsVisible(TRUE);
                        entry.fillUi->put_Visibility(WUX::Visibility_Visible);
                        entry.fillUi->put_Opacity(0.0);
                        entry.activeEffectBrush = brush;
                        entry.lastAppliedStyle = effStyle;
                        entry.lastForceNonce = st.forceNonce;
                        entry.lastIsDark = static_cast<int>(st.isDarkTheme);
                        return true;
                    }
                }
            }
            return true;
        }

        // Blur / Acrylic: Close() previous SpriteVisual & BackdropBrush before creating fresh ones (BUG-04)
        DetachAndReleaseSprite(entry, &factories);
        if (themeChanged) {
            entry.cachedAcrylicFactory.Reset();
        }
        const bool isDark = (st.isDarkTheme != 0);

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!EnsureAttachedSprite(entry, factories) || !entry.compositor) {
                ResetFillResources(entry, &factories);
                continue;
            }

            ComPtr<WUC::ICompositionEffectFactory> targetFactory;
            if (effStyle == leapaper::TAP_STYLE_BLUR) {
                if (!entry.cachedBlurFactory) {
                    entry.cachedBlurFactory = CreateBackdropEffectFactory(entry.compositor.Get(), BackdropBrushKind::Blur, isDark, factories);
                }
                targetFactory = entry.cachedBlurFactory;
            } else {
                if (!entry.cachedAcrylicFactory) {
                    entry.cachedAcrylicFactory = CreateBackdropEffectFactory(entry.compositor.Get(), BackdropBrushKind::Acrylic, isDark, factories);
                }
                targetFactory = entry.cachedAcrylicFactory;
            }

            ComPtr<WUC::ICompositionBackdropBrush> bdBrush;
            ComPtr<WUC::ICompositionBrush> targetBrush = CreateFreshBackdropBrush(entry.compositor.Get(), targetFactory.Get(), &bdBrush);
            if (!targetBrush) {
                ResetFillResources(entry, &factories);
                continue;
            }

            RestoreOriginalShapeFill(entry, &factories);
            HRESULT hr2   = entry.sprite->put_Brush(targetBrush.Get());
            HRESULT hr3   = entry.spriteVisual->put_IsVisible(TRUE);
            HRESULT hrVis = entry.fillUi->put_Visibility(WUX::Visibility_Visible);
            HRESULT hr1   = entry.fillUi->put_Opacity(0.0);
            if (SUCCEEDED(hrVis) && SUCCEEDED(hr1) && SUCCEEDED(hr2) && SUCCEEDED(hr3)) {
                entry.activeEffectBrush = targetBrush;
                entry.activeBackdropBrush = bdBrush;
                entry.lastAppliedStyle = effStyle;
                entry.lastForceNonce = st.forceNonce;
                entry.lastIsDark = static_cast<int>(st.isDarkTheme);
                return true;
            }
            CloseAndResetComPtr(targetBrush);
            CloseAndResetComPtr(bdBrush);
            if (IsDeadObjectHr(hr1) || IsDeadObjectHr(hr2) || IsDeadObjectHr(hr3)) {
                ResetFillResources(entry, &factories);
                return false;
            }
            ResetFillResources(entry, &factories);
        }
        return true;
    }

    static bool ApplyStrokeOnUiThread(StrokeEntry& entry, const leapaper::TapSharedState& st) {
        if (!entry.ui) return false;
        uint32_t effStyle = leapaper::TAP_STYLE_NORMAL;
        uint32_t effBorder = 1;
        ResolveMonitorAppearance(st, entry.taskbarHwnd, entry.monitorId, effStyle, effBorder);
        const int wantShow = (effBorder != 0) ? 1 : 0;
        const bool forced = (st.forceNonce != entry.lastForceNonce);
        if (!forced && !st.hostExiting && !st.restoreAll && entry.lastWantShow == wantShow) return true;
        HRESULT hr = entry.ui->put_Opacity(wantShow ? 1.0 : 0.0);
        if (SUCCEEDED(hr)) {
            entry.lastWantShow = wantShow;
            entry.lastForceNonce = st.forceNonce;
        }
        return !IsDeadObjectHr(hr);
    }

    bool DispatchUpdate(WPARAM mode) {
        std::vector<HWND> targets;
        {
            std::lock_guard<std::mutex> lock(_mtx);
            targets.reserve(_uiWindows.size());
            for (const auto& [tid, hwnd] : _uiWindows) {
                if (hwnd && IsWindow(hwnd)) targets.push_back(hwnd);
            }
        }
        const bool trackAck = (mode == kApplyRestoreAndAck ||
                               mode == kApplyRestoreAndDestroy ||
                               mode == kApplyDestroyOnly);
        if (trackAck) {
            _pendingRestoreAcks.store(static_cast<LONG>(targets.size()), std::memory_order_release);
        }
        if (mode == kApplyRestoreAndDestroy || mode == kApplyDestroyOnly) {
            std::lock_guard<std::mutex> lock(_mtx);
            _uiWindows.clear();
            _handleToKey.clear();
        }
        for (HWND hwnd : targets) {
            if (!PostMessageW(hwnd, kMsgApplyTapState, mode, 0) && trackAck) {
                if (_pendingRestoreAcks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    SignalRestoredEvent();
                }
            }
        }
        return !targets.empty();
    }

    void StartWatcher() {
        if (_watcherThread) return;
        _stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!_stopEvent) return;
        AddRef();
        _watcherThread = CreateThread(nullptr, 0, WatcherThreadProc, this, 0, nullptr);
        if (!_watcherThread) {
            CloseHandle(_stopEvent);
            _stopEvent = nullptr;
            Release();
        }
    }

    void StopWatcher() {
        if (_stopEvent) SetEvent(_stopEvent);
        if (_watcherThread) {
            WaitForSingleObject(_watcherThread, 1500);
            CloseHandle(_watcherThread);
            _watcherThread = nullptr;
        }
        if (_stopEvent) {
            CloseHandle(_stopEvent);
            _stopEvent = nullptr;
        }
    }

    static DWORD WINAPI WatcherThreadProc(LPVOID param) {
        auto* self = reinterpret_cast<LeapaperTapSite*>(param);
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HANDLE updateEvt = CreateEventW(nullptr, FALSE, FALSE, leapaper::kTapUpdateEvtName);
        HANDLE hostProc = nullptr;
        HWND hostHwnd = nullptr;
        uint32_t trackedPid = 0;
        uint64_t trackedSessionId = 0;
        uint32_t lastAppliedGen = 0;
        bool restoredAfterExit = false;

        const uint64_t selfHash = GetSelfTapHash();
        while (true) {
            bool pendingUiAttach = false;
            leapaper::TapSharedState st{};
            const ReadResult rr = self->ReadSharedStateEx(st);
            if (rr == ReadResult::Busy) {
                pendingUiAttach = true;
            } else if (rr == ReadResult::Ok) {
                if (st.expectedTapHash != 0 && st.expectedTapHash != selfHash) {
                    // A newer LeapaperTaskbarTAP.dll build has taken over: retire cleanly
                    // without requiring an explorer.exe restart.
                    self->_retired.store(true, std::memory_order_release);
                    g_siteReady.store(false, std::memory_order_release);
                    g_initStarted.store(false, std::memory_order_release);
                    ResetReadyEvent();
                    const WPARAM retireMode = restoredAfterExit ? kApplyDestroyOnly : kApplyRestoreAndDestroy;
                    if (!self->DispatchUpdate(retireMode)) {
                        SignalRestoredEvent();
                    }
                    self->CloseSharedState();
                    ComPtr<IVisualTreeService3> vtsToUnadvise;
                    {
                        std::lock_guard<std::mutex> lock(self->_mtx);
                        vtsToUnadvise = std::move(self->_vts);
                    }
                    if (vtsToUnadvise) {
                        vtsToUnadvise->UnadviseVisualTreeChange(self);
                    }
                    break;
                }
                if (st.hostExiting != 0) {
                    // Host is shutting down cleanly: restore stock brushes, ack host, and release IPC handles
                    // immediately so no stale mapping lingers for the next Leapaper launch.
                    if (!self->DispatchUpdate(kApplyRestoreAndAck)) {
                        SignalRestoredEvent();
                    }
                    self->CloseSharedState();
                    if (hostProc) { CloseHandle(hostProc); hostProc = nullptr; }
                    hostHwnd = nullptr;
                    trackedPid = 0;
                    trackedSessionId = 0;
                    lastAppliedGen = 0;
                    restoredAfterExit = true;
                } else {
                    restoredAfterExit = false;
                    if (st.hostPid != trackedPid || st.sessionId != trackedSessionId) {
                        if (hostProc) { CloseHandle(hostProc); hostProc = nullptr; }
                        if (st.hostPid != 0) {
                            hostProc = OpenProcess(SYNCHRONIZE, FALSE, st.hostPid);
                        }
                        hostHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(st.hostHwnd));
                        trackedPid = st.hostPid;
                        trackedSessionId = st.sessionId;
                        lastAppliedGen = 0; // Always force apply for a new host instance/session
                    }
                    // Cross-integrity fallback: if OpenProcess failed (elevated host), check IsWindow(hostHwnd)
                    if (!hostProc && hostHwnd && !IsWindow(hostHwnd)) {
                        self->CloseSharedState();
                        if (self->DispatchUpdate(kApplyRestore)) restoredAfterExit = true;
                        hostHwnd = nullptr;
                        trackedPid = 0;
                        trackedSessionId = 0;
                        lastAppliedGen = 0;
                    }
                    if (st.generation != lastAppliedGen) {
                        const WPARAM mode = (st.restoreAll != 0 || !st.enabled) ? kApplyRestore : kApplyNormal;
                        if (self->DispatchUpdate(mode)) {
                            lastAppliedGen = st.generation;
                        } else {
                            pendingUiAttach = true;
                        }
                    }
                }
            } else if (rr == ReadResult::Unavailable && !restoredAfterExit) {
                if (self->DispatchUpdate(kApplyRestore)) {
                    restoredAfterExit = true;
                }
                if (hostProc) { CloseHandle(hostProc); hostProc = nullptr; }
                trackedPid = 0;
                trackedSessionId = 0;
                lastAppliedGen = 0;
            }

            HANDLE handles[3]{};
            DWORD count = 0;
            handles[count++] = self->_stopEvent;
            if (updateEvt) handles[count++] = updateEvt;
            if (hostProc)  handles[count++] = hostProc;

            // Zero periodic wakeups while monitoring hostProc; relax cross-integrity IsWindow fallback to 10s (OPT-3)
            DWORD waitMs = pendingUiAttach ? 150u : ((hostProc || (restoredAfterExit && updateEvt)) ? INFINITE : 10000u);
            DWORD waitRes = WaitForMultipleObjects(count, handles, FALSE, waitMs);
            if (waitRes == WAIT_OBJECT_0) {
                break;
            }
            if (hostProc && waitRes == WAIT_OBJECT_0 + (updateEvt ? 2u : 1u)) {
                // Host process terminated (possibly crashed/killed). Only restore & close if no newer
                // host instance has already taken over the shared mapping.
                leapaper::TapSharedState latest{};
                const bool superseded = self->ReadSharedState(latest) &&
                                        latest.hostExiting == 0 &&
                                        (latest.hostPid != trackedPid || latest.sessionId != trackedSessionId);
                CloseHandle(hostProc);
                hostProc = nullptr;
                trackedPid = 0;
                trackedSessionId = 0;
                lastAppliedGen = 0;
                if (!superseded) {
                    self->CloseSharedState();
                    if (self->DispatchUpdate(kApplyRestore)) restoredAfterExit = true;
                }
            }
        }

        if (hostProc) CloseHandle(hostProc);
        if (updateEvt) CloseHandle(updateEvt);
        self->Release();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 0;
    }

    std::atomic<ULONG> _refs{ 1 };
    ComPtr<IUnknown> _site;
    ComPtr<IXamlDiagnostics> _xamlDiag;
    ComPtr<IVisualTreeService3> _vts;

    std::mutex _mtx;
    std::unordered_map<DWORD, HWND> _uiWindows;
    std::unordered_map<InstanceHandle, InstanceHandle> _handleToKey;
    std::unordered_map<InstanceHandle, FillEntry> _fills;
    std::unordered_map<InstanceHandle, StrokeEntry> _strokes;
    std::unordered_map<InstanceHandle, ThemeRootEntry> _themeRoots;
    std::unordered_map<DWORD, PendingDrops> _pendingDrops;
    std::unordered_map<DWORD, std::shared_ptr<UiThreadFactories>> _uiFactories;

    std::mutex _ipcMtx;
    HANDLE _ipcMap = nullptr;
    const void* _ipcView = nullptr;

    std::atomic<LONG> _pendingRestoreAcks{ 0 };
    std::atomic<bool> _retired{ false };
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
        ComPtr<LeapaperTapSite> site;
        site.Attach(new LeapaperTapSite());
        return site->QueryInterface(riid, ppv);
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) ++g_moduleRefs;
        else --g_moduleRefs;
        return S_OK;
    }

private:
    std::atomic<ULONG> _refs{ 1 };
};

struct DiagAttemptCtx {
    PFN_InitializeXamlDiagnosticsEx fn = nullptr;
    HMODULE xamlModRef = nullptr;
    wchar_t endpoint[48]{};
    wchar_t dllPath[MAX_PATH]{};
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
        ctx->hr.store(ctx->fn(ctx->endpoint, ctx->pid, nullptr, ctx->dllPath, leapaper::CLSID_LeapaperTaskbarTAP, nullptr));
        if (SUCCEEDED(coHr)) CoUninitialize();
    }
    g_inFlightDiagAttempts.fetch_sub(1, std::memory_order_acq_rel);
    if (modToFree) FreeLibrary(modToFree);
    return 0;
}

static DWORD WINAPI InitXamlDiagnosticsCoordinatorProc(LPVOID) {
    wchar_t selfPath[MAX_PATH]{};
    DWORD selfLen = GetModuleFileNameW(g_hInst, selfPath, MAX_PATH);
    if (selfLen == 0 || selfLen >= MAX_PATH) {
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

    auto initDiag = reinterpret_cast<PFN_InitializeXamlDiagnosticsEx>(
        GetProcAddress(xamlMod, "InitializeXamlDiagnosticsEx"));
    if (!initDiag) {
        if (loadedXaml) FreeLibrary(xamlMod);
        g_initStarted.store(false);
        return 0;
    }

    DWORD selfPid = GetCurrentProcessId();
    // Bound attempts (12) and concurrent hung RPC calls (max 2) so explorer.exe never accumulates leaked threads (BUG-11)
    for (int attempt = 1; attempt <= 12; ++attempt) {
        if (g_siteReady.load()) break;
        if (g_inFlightDiagAttempts.load(std::memory_order_acquire) >= 2) break;
        auto ctx = std::make_shared<DiagAttemptCtx>();
        ctx->fn = initDiag;
        // Hold per-thread module reference so Windows.UI.Xaml.dll can never be unloaded under a hung RPC call (P0-1)
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(initDiag),
            &ctx->xamlModRef);
        swprintf_s(ctx->endpoint, L"VisualDiagConnection%d", attempt);
        wcscpy_s(ctx->dllPath, selfPath);
        ctx->pid = selfPid;

        auto* threadArg = new std::shared_ptr<DiagAttemptCtx>(ctx);
        DWORD waitRes = WAIT_FAILED;
        g_inFlightDiagAttempts.fetch_add(1, std::memory_order_acq_rel);
        HANDLE hAttempt = CreateThread(nullptr, 0, SingleAttemptThreadProc, threadArg, 0, nullptr);
        if (hAttempt) {
            waitRes = WaitForSingleObject(hAttempt, 3000);
            CloseHandle(hAttempt);
        } else {
            g_inFlightDiagAttempts.fetch_sub(1, std::memory_order_acq_rel);
            if (ctx->xamlModRef) {
                FreeLibrary(ctx->xamlModRef);
                ctx->xamlModRef = nullptr;
            }
            delete threadArg;
        }
        if (SUCCEEDED(ctx->hr.load()) || g_siteReady.load()) break;
        Sleep(waitRes == WAIT_OBJECT_0 ? 50u : 200u);
    }

    if (loadedXaml && g_inFlightDiagAttempts.load(std::memory_order_acquire) == 0) {
        FreeLibrary(xamlMod);
    }
    // Allow future attach retries if XAML diagnostics failed to initialize this time.
    if (!g_siteReady.load()) {
        g_initStarted.store(false);
    }
    return 0;
}

static void StartTapInitOnce() {
    if (g_siteReady.load()) {
        LeapaperTapSite::SignalReadyEvent();
        return;
    }
    if (g_initStarted.exchange(true)) return;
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
    ComPtr<TapClassFactory> factory;
    factory.Attach(new TapClassFactory());
    return factory->QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() {
    return g_moduleRefs.load() == 0 ? S_OK : S_FALSE;
}
