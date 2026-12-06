#include "seamless_loop_source.h"
#include "srw_lock.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <iterator>
#include <new>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace leapaper {

namespace {

using PfnMFCreateSourceResolver = HRESULT(STDAPICALLTYPE*)(IMFSourceResolver**);

PfnMFCreateSourceResolver ResolveMFCreateSourceResolver() {
    static const PfnMFCreateSourceResolver fn = []() -> PfnMFCreateSourceResolver {
        HMODULE mod = LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return nullptr;
        return reinterpret_cast<PfnMFCreateSourceResolver>(
            reinterpret_cast<void*>(GetProcAddress(mod, "MFCreateSourceResolver")));
    }();
    return fn;
}

// Rewrites the VT_I8 presentation timestamp payload (and MF_EVENT_SOURCE_ACTUAL_START if present)
// of MESourceStarted / MESourceSeeked / MEStreamStarted / MEStreamSeeked while preserving all other
// event attributes so Media Engine's presentation clock stays aligned with our continuous timeline.
HRESULT QueueEventWithShiftedTime(IMFMediaEventQueue* eq, IMFMediaEvent* ev, LONGLONG offset) {
    if (!eq || !ev) return E_POINTER;
    if (offset == 0) return eq->QueueEvent(ev);

    MediaEventType met = MEUnknown;
    GUID extType = GUID_NULL;
    HRESULT status = S_OK;
    ev->GetType(&met);
    ev->GetExtendedType(&extType);
    ev->GetStatus(&status);

    PROPVARIANT var{};
    PropVariantInit(&var);
    const bool hasI8 = SUCCEEDED(ev->GetValue(&var)) && var.vt == VT_I8;
    UINT64 actualStart = 0;
    const bool hasActualStart = SUCCEEDED(ev->GetUINT64(MF_EVENT_SOURCE_ACTUAL_START, &actualStart));
    if (hasI8 || hasActualStart) {
        if (hasI8) var.hVal.QuadPart += offset;
        ComPtr<IMFMediaEvent> newEv;
        HRESULT hr = MFCreateMediaEvent(met, extType, status, hasI8 ? &var : nullptr, &newEv);
        if (SUCCEEDED(hr) && newEv) {
            ev->CopyAllItems(newEv.Get());
            if (hasActualStart) {
                const LONGLONG shiftedActual = static_cast<LONGLONG>(actualStart) + offset;
                if (shiftedActual >= 0) {
                    newEv->SetUINT64(MF_EVENT_SOURCE_ACTUAL_START, static_cast<UINT64>(shiftedActual));
                }
            }
            hr = eq->QueueEvent(newEv.Get());
        } else if (hasI8) {
            hr = eq->QueueEventParamVar(met, extType, status, &var);
        } else {
            hr = eq->QueueEvent(ev);
        }
        PropVariantClear(&var);
        return hr;
    }
    PropVariantClear(&var);
    return eq->QueueEvent(ev);
}

class LoopingMediaSource;

// Wraps one IMFMediaStream of the underlying demuxer. On cycle 0 samples pass through unmodified
// while measuring the true presentation span [minPts, maxEndPts). On cycle k >= 1 every sample's
// PTS and DTS are shifted by k * cycleDuration, MFSampleExtension_Discontinuity is stripped from
// the loop-boundary IDR sample so the hardware decoder stays continuous, and parked RequestSample
// tokens from Media Engine are fulfilled seamlessly once the demuxer restarts at 0.
class LoopingMediaStream final : public IMFMediaStream, public IMFAsyncCallback {
public:
    LoopingMediaStream(LoopingMediaSource* parent, DWORD streamId, IMFStreamDescriptor* sd,
                       bool isVideo, LONGLONG defaultDur, LONGLONG initialOffset)
        : _streamId(streamId), _sd(sd), _isVideo(isVideo), _defaultDur(defaultDur),
          _parent(parent), _measureCycle0(initialOffset == 0), _cycleOffset(initialOffset) {
        MFCreateEventQueue(&_events);
    }

    ~LoopingMediaStream() { Shutdown(); }

    void AttachInner(IMFMediaStream* inner);

    void SetSelected(bool sel) {
        SrwLockGuard lk(_mtx);
        _selected = sel;
        if (!sel) {
            _atEos = false;
            _ignoredWrapStarts = 0;
            _pendingExternalSeek = false;
            _pendingTokens.clear();
            _inFlight = 0;
        }
    }
    bool IsSelected() const {
        SrwLockGuard lk(_mtx);
        return _selected;
    }
    bool IsWrapping() const {
        SrwLockGuard lk(_mtx);
        return _selected && _ignoredWrapStarts > 0;
    }
    bool IsVideo() const noexcept { return _isVideo; }
    DWORD StreamId() const noexcept { return _streamId; }

    bool IsAtEos() const {
        SrwLockGuard lk(_mtx);
        return !_selected || _atEos;
    }

    bool HasBounds() const {
        SrwLockGuard lk(_mtx);
        return _hasBounds;
    }
    LONGLONG MeasuredSpan() const {
        SrwLockGuard lk(_mtx);
        return (_hasBounds && _maxEndPts > _minPts) ? (_maxEndPts - _minPts) : 0;
    }
    LONGLONG LastEmittedEnd() const {
        SrwLockGuard lk(_mtx);
        return _lastEmittedEnd;
    }

    void SetPaused(bool paused) {
        SrwLockGuard lk(_mtx);
        _paused = paused;
    }

    void PrepareWrap(LONGLONG nextOffset) {
        SrwLockGuard lk(_mtx);
        _atEos = false;
        ++_ignoredWrapStarts;
        _clearNextDiscontinuity = true;
        _trimWrapAudioOverlap = !_isVideo && _hasEmitted;
        _measureCycle0 = false;
        _lastRawPts = -1;
        _cycleOffset = nextOffset;
        _inFlight = 0;
    }

    void PrepareExternalStart(bool seeked, LONGLONG offset, LONGLONG requestedAbsolutePos) {
        SrwLockGuard lk(_mtx);
        _paused = false;
        _clearNextDiscontinuity = false;
        _trimWrapAudioOverlap = false;
        // Always sync _cycleOffset (including on VT_EMPTY resume) so every stream stays aligned.
        _cycleOffset = offset;
        if (seeked) {
            _atEos = false;
            _pendingExternalSeek = true;
            _pendingTokens.clear();
            _inFlight = 0;
            _hasEmitted = false;
            _lastEmittedEnd = requestedAbsolutePos;
            _lastRawPts = -1;
            if (offset == 0 && requestedAbsolutePos == 0) {
                _measureCycle0 = true;
                _hasBounds = false;
                _minPts = 0;
                _maxEndPts = 0;
            } else {
                _measureCycle0 = false;
            }
        }
    }

    void CancelWrap() {
        SrwLockGuard lk(_mtx);
        if (_ignoredWrapStarts > 0) --_ignoredWrapStarts;
        _clearNextDiscontinuity = false;
        _trimWrapAudioOverlap = false;
    }

    void DrainPendingRequests();

    void Shutdown() {
        ComPtr<IMFMediaEventQueue> eq;
        ComPtr<LoopingMediaSource> parent;
        {
            SrwLockGuard lk(_mtx);
            _shutdown = true;
            _pendingTokens.clear();
            _inFlight = 0;
            _inner.Reset();
            eq = std::move(_events);
            parent = std::move(_parent);
        }
        if (eq) eq->Shutdown();
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
            riid == __uuidof(IMFMediaStream)) {
            *ppv = static_cast<IMFMediaStream*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&_ref);
        if (r == 0) delete this;
        return r;
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->GetEvent(flags, ppEvent) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->BeginGetEvent(cb, state) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* res, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->EndGetEvent(res, ppEvent) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID extType, HRESULT status, const PROPVARIANT* val) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->QueueEventParamVar(met, extType, status, val) : MF_E_SHUTDOWN;
    }

    // IMFMediaStream
    STDMETHODIMP GetMediaSource(IMFMediaSource** ppSource) override;
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** ppSD) override {
        if (!ppSD) return E_POINTER;
        SrwLockGuard lk(_mtx);
        if (_shutdown) return MF_E_SHUTDOWN;
        *ppSD = _sd.Get();
        if (*ppSD) (*ppSD)->AddRef();
        return *ppSD ? S_OK : E_UNEXPECTED;
    }
    STDMETHODIMP RequestSample(IUnknown* pToken) override;

    // IMFAsyncCallback (inner stream event pump)
    STDMETHODIMP GetParameters(DWORD* flags, DWORD* queue) override {
        if (!flags || !queue) return E_POINTER;
        *flags = 0;
        *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return S_OK;
    }
    STDMETHODIMP Invoke(IMFAsyncResult* pRes) override;

private:
    LONG _ref = 1;
    DWORD _streamId;
    ComPtr<IMFStreamDescriptor> _sd;
    bool _isVideo;
    LONGLONG _defaultDur;

    mutable SrwLock _mtx;
    ComPtr<LoopingMediaSource> _parent;
    bool _shutdown = false;
    bool _selected = false;
    bool _paused = false;
    bool _atEos = false;
    int _ignoredWrapStarts = 0;
    bool _pendingExternalSeek = false;
    bool _clearNextDiscontinuity = false;
    bool _trimWrapAudioOverlap = false;
    bool _hasEmitted = false;
    bool _measureCycle0 = false;
    bool _hasBounds = false;
    LONGLONG _minPts = 0;
    LONGLONG _maxEndPts = 0;
    LONGLONG _lastRawPts = -1;
    LONGLONG _inferredDur = 0;
    LONGLONG _cycleOffset = 0;
    LONGLONG _lastEmittedEnd = 0;
    int _inFlight = 0;
    std::deque<ComPtr<IUnknown>> _pendingTokens;
    ComPtr<IMFMediaStream> _inner;
    ComPtr<IMFMediaEventQueue> _events;
};

class LoopingMediaSource final : public IMFMediaSource, public IMFAsyncCallback {
public:
    explicit LoopingMediaSource(IMFMediaSource* inner) : _inner(inner) {
        MFCreateEventQueue(&_events);
    }

    ~LoopingMediaSource() { Shutdown(); }

    HRESULT Init() {
        if (!_inner || !_events) return E_UNEXPECTED;
        // Detach _inner on any initialization failure so a subsequent Shutdown() of the unused
        // wrapper does not shut down the caller's underlying source when falling back to native MF.
        auto failInit = [this](HRESULT hr) {
            _inner.Reset();
            _innerPd.Reset();
            _publicPd.Reset();
            return hr;
        };

        HRESULT hr = _inner->CreatePresentationDescriptor(&_innerPd);
        if (FAILED(hr) || !_innerPd) return failInit(FAILED(hr) ? hr : E_FAIL);

        // Require at least one video stream and a sane finite duration in [0.2 s, 24 h];
        // degenerate or unbounded clips stay on the native Media Engine path (and bounding
        // pdDur avoids signed LONGLONG wrap/overflow during long continuous looping).
        UINT64 pdDur = 0;
        constexpr UINT64 kMaxPdDuration = 86400ULL * 10000000ULL;
        if (FAILED(_innerPd->GetUINT64(MF_PD_DURATION, &pdDur)) || pdDur < 2000000ULL || pdDur > kMaxPdDuration) {
            return failInit(MF_E_INVALIDMEDIATYPE);
        }
        DWORD streamCount = 0;
        bool hasVideo = false;
        if (SUCCEEDED(_innerPd->GetStreamDescriptorCount(&streamCount))) {
            for (DWORD i = 0; i < streamCount; ++i) {
                BOOL sel = FALSE;
                ComPtr<IMFStreamDescriptor> sd;
                if (SUCCEEDED(_innerPd->GetStreamDescriptorByIndex(i, &sel, &sd)) && sd) {
                    ComPtr<IMFMediaTypeHandler> mth;
                    GUID major{};
                    if (SUCCEEDED(sd->GetMediaTypeHandler(&mth)) && mth &&
                        SUCCEEDED(mth->GetMajorType(&major)) && major == MFMediaType_Video) {
                        hasVideo = true;
                        break;
                    }
                }
            }
        }
        if (!hasVideo) return failInit(MF_E_INVALIDMEDIATYPE);
        _pdDuration = static_cast<LONGLONG>(pdDur);

        hr = _innerPd->Clone(&_publicPd);
        if (FAILED(hr) || !_publicPd) return failInit(FAILED(hr) ? hr : E_FAIL);
        // Omitting MF_PD_DURATION tells Media Engine this stream is continuous/unbounded so it
        // never triggers its own EOS drain or seek cycle.
        _publicPd->DeleteItem(MF_PD_DURATION);
        // Defer _inner->BeginGetEvent() until the caller actually pumps or starts this source so a
        // cancelled/superseded BeginCreateObject never leaves a COM reference cycle with _inner.
        return S_OK;
    }

    HRESULT EnsureInnerPumpStarted() {
        ComPtr<IMFMediaSource> inner;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown || !_inner) return MF_E_SHUTDOWN;
            if (_innerPumpStarted) return S_OK;
            _innerPumpStarted = true;
            inner = _inner;
        }
        const HRESULT hr = inner->BeginGetEvent(this, nullptr);
        if (FAILED(hr)) {
            SrwLockGuard lk(_mtx);
            _innerPumpStarted = false;
        }
        return hr;
    }

    void OnStreamReachedEos();
    void OnWrapProgress();
    bool IsVideoWaitingForAudio() const noexcept {
        return _videoWaitingForAudio.load(std::memory_order_acquire);
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
            riid == __uuidof(IMFMediaSource)) {
            *ppv = static_cast<IMFMediaSource*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&_ref);
        if (r == 0) delete this;
        return r;
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** ppEvent) override {
        const HRESULT pumpHr = EnsureInnerPumpStarted();
        if (FAILED(pumpHr)) return pumpHr;
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->GetEvent(flags, ppEvent) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override {
        const HRESULT pumpHr = EnsureInnerPumpStarted();
        if (FAILED(pumpHr)) return pumpHr;
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->BeginGetEvent(cb, state) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* res, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->EndGetEvent(res, ppEvent) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID extType, HRESULT status, const PROPVARIANT* val) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            eq = _events;
        }
        return eq ? eq->QueueEventParamVar(met, extType, status, val) : MF_E_SHUTDOWN;
    }

    // IMFMediaSource
    STDMETHODIMP GetCharacteristics(DWORD* pdwCharacteristics) override {
        if (!pdwCharacteristics) return E_POINTER;
        SrwLockGuard lk(_mtx);
        if (_shutdown) return MF_E_SHUTDOWN;
        *pdwCharacteristics = MFMEDIASOURCE_CAN_PAUSE;
        return S_OK;
    }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** ppPD) override {
        if (!ppPD) return E_POINTER;
        SrwLockGuard lk(_mtx);
        if (_shutdown || !_publicPd) return MF_E_SHUTDOWN;
        return _publicPd->Clone(ppPD);
    }
    STDMETHODIMP Start(IMFPresentationDescriptor* pPD, const GUID* pTimeFormat, const PROPVARIANT* pStartPos) override {
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown || !_inner || !_innerPd) return MF_E_SHUTDOWN;
            if (HasActiveWrapLocked()) {
                // Serialize external Start() behind the in-flight loop wrap so the inner demuxer
                // cannot coalesce the two seeks into a single MESourceSeeked/MEStreamSeeked that
                // our wrap filter would swallow (hanging Media Engine), nor emit wrap samples
                // shifted by the external start's _cycleOffset.
                _pendingExternalStart.Clear();
                _pendingExternalStart.pd = pPD;
                _pendingExternalStart.timeFormat = pTimeFormat ? *pTimeFormat : GUID_NULL;
                if (pStartPos) {
                    const HRESULT copyHr = PropVariantCopy(&_pendingExternalStart.startPos, pStartPos);
                    if (FAILED(copyHr)) return copyHr;
                    _pendingExternalStart.hasStartPos = true;
                }
                _pendingExternalStart.active = true;
                return S_OK;
            }
        }
        return ExecuteExternalStart(pPD, pTimeFormat ? *pTimeFormat : GUID_NULL, pStartPos);
    }

    HRESULT ExecuteExternalStart(IMFPresentationDescriptor* pPD, const GUID& timeFormat, const PROPVARIANT* pStartPos) {
        const HRESULT pumpHr = EnsureInnerPumpStarted();
        if (FAILED(pumpHr)) return pumpHr;
        ComPtr<IMFMediaSource> inner;
        ComPtr<IMFPresentationDescriptor> innerPd;
        PROPVARIANT mappedPos{};
        PropVariantInit(&mappedPos);
        const PROPVARIANT* forwardPos = pStartPos;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown || !_inner || !_innerPd) return MF_E_SHUTDOWN;
            inner = _inner;

            // Mirror caller's stream selections.
            DWORD count = 0;
            if (pPD && SUCCEEDED(pPD->GetStreamDescriptorCount(&count))) {
                for (DWORD i = 0; i < count; ++i) {
                    BOOL sel = FALSE;
                    ComPtr<IMFStreamDescriptor> sd;
                    if (SUCCEEDED(pPD->GetStreamDescriptorByIndex(i, &sel, &sd)) && sd) {
                        DWORD id = 0;
                        sd->GetStreamIdentifier(&id);
                        if (sel) _innerPd->SelectStream(i);
                        else _innerPd->DeselectStream(i);
                        for (auto& s : _streams) {
                            if (s->StreamId() == id) s->SetSelected(sel != FALSE);
                        }
                    }
                }
            }

            const bool isResume = (!pStartPos || pStartPos->vt == VT_EMPTY);
            if (isResume) {
                _externalStartOffset = _cycleIndex * _cycleDuration;
                bool videoStillAtEos = false;
                for (auto& s : _streams) {
                    s->PrepareExternalStart(false, _externalStartOffset, 0);
                    if (s->IsSelected() && s->IsVideo() && s->IsAtEos()) videoStillAtEos = true;
                }
                _videoWaitingForAudio.store(videoStillAtEos, std::memory_order_release);
            } else if (pStartPos->vt == VT_I8) {
                _videoWaitingForAudio.store(false, std::memory_order_release);
                // Map an absolute presentation-clock position back into [0, cycleDuration) so the
                // inner demuxer never seeks past EOF.
                const LONGLONG reqPos = std::max<LONGLONG>(0, pStartPos->hVal.QuadPart);
                const LONGLONG dur = _cycleDuration > 0 ? _cycleDuration : _pdDuration;
                LONGLONG innerPos = reqPos;
                if (dur > 0 && reqPos > 0) {
                    _cycleIndex = reqPos / dur;
                    innerPos = reqPos % dur;
                    if (_cycleDuration == 0) _cycleDuration = dur;
                } else {
                    _cycleIndex = 0;
                    innerPos = 0;
                }
                _externalStartOffset = _cycleIndex * _cycleDuration;
                mappedPos.vt = VT_I8;
                mappedPos.hVal.QuadPart = innerPos;
                forwardPos = &mappedPos;
                for (auto& s : _streams) s->PrepareExternalStart(true, _externalStartOffset, reqPos);
            }
            innerPd = _innerPd;
        }
        const HRESULT hr = inner->Start(innerPd.Get(), &timeFormat, forwardPos);
        PropVariantClear(&mappedPos);
        return hr;
    }
    STDMETHODIMP Stop() override {
        ComPtr<IMFMediaSource> inner;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            _pendingExternalStart.Clear();
            _videoWaitingForAudio.store(false, std::memory_order_release);
            inner = _inner;
        }
        return inner ? inner->Stop() : MF_E_SHUTDOWN;
    }
    STDMETHODIMP Pause() override {
        ComPtr<IMFMediaSource> inner;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return MF_E_SHUTDOWN;
            _pendingExternalStart.Clear();
            for (auto& s : _streams) s->SetPaused(true);
            inner = _inner;
        }
        return inner ? inner->Pause() : MF_E_SHUTDOWN;
    }
    STDMETHODIMP Shutdown() override {
        ComPtr<IMFMediaSource> inner;
        ComPtr<IMFMediaEventQueue> eq;
        std::vector<ComPtr<LoopingMediaStream>> streams;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return S_OK;
            _shutdown = true;
            _ignoredWrapStarts = 0;
            _pendingExternalStart.Clear();
            _videoWaitingForAudio.store(false, std::memory_order_release);
            inner = std::move(_inner);
            eq = std::move(_events);
            streams.swap(_streams);
            _innerPd.Reset();
            _publicPd.Reset();
        }
        for (auto& s : streams) s->Shutdown();
        if (inner) inner->Shutdown();
        if (eq) eq->Shutdown();
        return S_OK;
    }

    // IMFAsyncCallback (inner source event pump)
    STDMETHODIMP GetParameters(DWORD* flags, DWORD* queue) override {
        if (!flags || !queue) return E_POINTER;
        *flags = 0;
        *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return S_OK;
    }
    STDMETHODIMP Invoke(IMFAsyncResult* pRes) override {
        ComPtr<IMFMediaSource> inner;
        {
            SrwLockGuard lk(_mtx);
            if (_shutdown) return S_OK;
            inner = _inner;
        }
        if (!inner) return S_OK;

        ComPtr<IMFMediaEvent> ev;
        if (FAILED(inner->EndGetEvent(pRes, &ev)) || !ev) return S_OK;

        MediaEventType met = MEUnknown;
        ev->GetType(&met);
        HRESULT status = S_OK;
        ev->GetStatus(&status);

        if (met == MENewStream || met == MEUpdatedStream) {
            PROPVARIANT var{};
            PropVariantInit(&var);
            if (SUCCEEDED(ev->GetValue(&var)) && var.vt == VT_UNKNOWN && var.punkVal) {
                ComPtr<IMFMediaStream> innerStream;
                if (SUCCEEDED(var.punkVal->QueryInterface(IID_PPV_ARGS(&innerStream))) && innerStream) {
                    ComPtr<IMFStreamDescriptor> sd;
                    DWORD id = 0;
                    if (SUCCEEDED(innerStream->GetStreamDescriptor(&sd)) && sd &&
                        SUCCEEDED(sd->GetStreamIdentifier(&id))) {
                        ComPtr<LoopingMediaStream> wrapper;
                        bool wrapping = false;
                        bool created = false;
                        bool needCreate = false;
                        ComPtr<IMFMediaEventQueue> eq;
                        {
                            SrwLockGuard lk(_mtx);
                            if (!_shutdown) {
                                wrapping = (_ignoredWrapStarts > 0);
                                eq = _events;
                                for (auto& s : _streams) {
                                    if (s->StreamId() == id) {
                                        wrapper = s;
                                        wrapper->SetSelected(true);
                                        break;
                                    }
                                }
                                needCreate = !wrapper;
                            }
                        }
                        if (needCreate) {
                            bool isVideo = false;
                            LONGLONG defaultDur = 0;
                            ComPtr<IMFMediaTypeHandler> mth;
                            if (SUCCEEDED(sd->GetMediaTypeHandler(&mth)) && mth) {
                                GUID major{};
                                if (SUCCEEDED(mth->GetMajorType(&major)) && major == MFMediaType_Video) {
                                    isVideo = true;
                                    ComPtr<IMFMediaType> mt;
                                    UINT32 num = 0, den = 0;
                                    if (SUCCEEDED(mth->GetCurrentMediaType(&mt)) && mt &&
                                        SUCCEEDED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &num, &den)) &&
                                        num > 0 && den > 0) {
                                        defaultDur = static_cast<LONGLONG>(std::llround(1e7 * den / num));
                                    }
                                }
                            }
                            SrwLockGuard lk(_mtx);
                            if (!_shutdown) {
                                wrapping = (_ignoredWrapStarts > 0);
                                eq = _events;
                                for (auto& s : _streams) {
                                    if (s->StreamId() == id) {
                                        wrapper = s;
                                        wrapper->SetSelected(true);
                                        break;
                                    }
                                }
                                if (!wrapper) {
                                    const LONGLONG initOffset = _cycleIndex * _cycleDuration;
                                    wrapper.Attach(new (std::nothrow) LoopingMediaStream(
                                        this, id, sd.Get(), isVideo, defaultDur, initOffset));
                                    if (wrapper) {
                                        wrapper->SetSelected(true);
                                        _streams.push_back(wrapper);
                                        created = true;
                                    }
                                }
                            }
                        }
                        if (wrapper) {
                            wrapper->AttachInner(innerStream.Get());
                            if (!wrapping && eq) {
                                PROPVARIANT outVar{};
                                PropVariantInit(&outVar);
                                outVar.vt = VT_UNKNOWN;
                                outVar.punkVal = static_cast<IMFMediaStream*>(wrapper.Get());
                                outVar.punkVal->AddRef();
                                eq->QueueEventParamVar(created ? MENewStream : MEUpdatedStream, GUID_NULL, status, &outVar);
                                PropVariantClear(&outVar);
                            }
                        }
                    }
                }
            }
            PropVariantClear(&var);
        } else if (met == MEEndOfPresentation) {
            // Swallow the underlying demuxer's presentation-end notification: our continuous
            // looping wrapper seeks the demuxer back to 0 seamlessly so Media Engine must never
            // treat a cycle boundary as end-of-presentation.
        } else if (met == MESourceStarted || met == MESourceSeeked) {
            bool swallowed = false;
            bool wrapFailed = false;
            bool checkPendingStart = false;
            LONGLONG startOffset = 0;
            ComPtr<IMFMediaEventQueue> eq;
            {
                SrwLockGuard lk(_mtx);
                if (!_shutdown) {
                    if (_ignoredWrapStarts > 0) {
                        --_ignoredWrapStarts;
                        swallowed = true;
                        if (FAILED(status)) {
                            wrapFailed = true;
                            _pendingExternalStart.Clear();
                            eq = _events;
                        } else if (_ignoredWrapStarts == 0) {
                            checkPendingStart = true;
                        }
                    } else {
                        startOffset = _externalStartOffset;
                        eq = _events;
                    }
                }
            }
            if (wrapFailed && eq) {
                eq->QueueEventParamVar(MEError, GUID_NULL, status, nullptr);
            } else if (!swallowed && eq) {
                QueueEventWithShiftedTime(eq.Get(), ev.Get(), startOffset);
            } else if (checkPendingStart) {
                OnWrapProgress();
            }
        } else {
            ComPtr<IMFMediaEventQueue> eq;
            {
                SrwLockGuard lk(_mtx);
                if (!_shutdown) eq = _events;
            }
            if (eq) eq->QueueEvent(ev.Get());
        }

        {
            SrwLockGuard lk(_mtx);
            if (_shutdown || !_inner) return S_OK;
            inner = _inner;
        }
        inner->BeginGetEvent(this, nullptr);
        return S_OK;
    }

private:
    struct PendingExternalStart {
        bool active = false;
        bool hasStartPos = false;
        ComPtr<IMFPresentationDescriptor> pd;
        GUID timeFormat = GUID_NULL;
        PROPVARIANT startPos{};

        PendingExternalStart() { PropVariantInit(&startPos); }
        ~PendingExternalStart() { Clear(); }
        PendingExternalStart(const PendingExternalStart&) = delete;
        PendingExternalStart& operator=(const PendingExternalStart&) = delete;
        void Clear() {
            active = false;
            hasStartPos = false;
            pd.Reset();
            timeFormat = GUID_NULL;
            PropVariantClear(&startPos);
        }
    };

    bool HasActiveWrapLocked() const {
        if (_ignoredWrapStarts > 0) return true;
        for (const auto& s : _streams) {
            if (s && s->IsWrapping()) return true;
        }
        return false;
    }

    LONG _ref = 1;
    SrwLock _mtx;
    bool _shutdown = false;
    bool _innerPumpStarted = false;
    int _ignoredWrapStarts = 0;
    PendingExternalStart _pendingExternalStart;
    std::atomic<bool> _videoWaitingForAudio{ false };
    LONGLONG _pdDuration = 0;
    LONGLONG _cycleDuration = 0;
    LONGLONG _cycleIndex = 0;
    LONGLONG _externalStartOffset = 0;
    ComPtr<IMFMediaSource> _inner;
    ComPtr<IMFPresentationDescriptor> _innerPd;
    ComPtr<IMFPresentationDescriptor> _publicPd;
    ComPtr<IMFMediaEventQueue> _events;
    std::vector<ComPtr<LoopingMediaStream>> _streams;
};

STDMETHODIMP LoopingMediaStream::GetMediaSource(IMFMediaSource** ppSource) {
    if (!ppSource) return E_POINTER;
    SrwLockGuard lk(_mtx);
    if (_shutdown || !_parent) return MF_E_SHUTDOWN;
    *ppSource = _parent.Get();
    (*ppSource)->AddRef();
    return S_OK;
}

void LoopingMediaStream::AttachInner(IMFMediaStream* inner) {
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown || _inner.Get() == inner) return;
        _inner = inner;
    }
    // Pass `inner` as the async state so Invoke() always calls EndGetEvent() on the exact stream
    // that initiated this pump and discards callbacks from any superseded stream.
    if (inner) inner->BeginGetEvent(this, inner);
}

STDMETHODIMP LoopingMediaStream::RequestSample(IUnknown* pToken) {
    ComPtr<IMFMediaStream> inner;
    bool issueNow = false;
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown) return MF_E_SHUTDOWN;
        _pendingTokens.emplace_back(pToken);
        if (!_atEos && _ignoredWrapStarts == 0 && !_pendingExternalSeek && !_paused && _inner) {
            inner = _inner;
            ++_inFlight;
            issueNow = true;
        }
    }
    if (issueNow) {
        const HRESULT hr = inner->RequestSample(nullptr);
        if (FAILED(hr)) {
            ComPtr<LoopingMediaSource> parentForEos;
            {
                SrwLockGuard lk(_mtx);
                if (_inFlight > 0) --_inFlight;
                if (!_shutdown && hr == MF_E_END_OF_STREAM && _ignoredWrapStarts == 0 && !_pendingExternalSeek) {
                    _atEos = true;
                    _inFlight = 0;
                    parentForEos = _parent;
                } else if (!_shutdown && (_atEos || _ignoredWrapStarts > 0 || _pendingExternalSeek || _paused ||
                                          hr == MF_E_INVALIDREQUEST || hr == MF_E_NOTACCEPTING ||
                                          hr == MF_E_END_OF_STREAM || hr == MF_E_MEDIA_SOURCE_WRONGSTATE)) {
                    return S_OK;
                } else {
                    for (auto it = _pendingTokens.rbegin(); it != _pendingTokens.rend(); ++it) {
                        if (it->Get() == pToken) {
                            _pendingTokens.erase(std::next(it).base());
                            break;
                        }
                    }
                    return hr;
                }
            }
            if (parentForEos) parentForEos->OnStreamReachedEos();
        }
    }
    return S_OK;
}

void LoopingMediaStream::DrainPendingRequests() {
    ComPtr<IMFMediaStream> inner;
    int toIssue = 0;
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown || _atEos || _ignoredWrapStarts > 0 || _pendingExternalSeek || _paused || !_inner) return;
        const int pending = static_cast<int>(_pendingTokens.size());
        if (pending > _inFlight) {
            toIssue = pending - _inFlight;
            _inFlight = pending;
            inner = _inner;
        }
    }
    ComPtr<LoopingMediaSource> parentForEos;
    for (int i = 0; i < toIssue; ++i) {
        const HRESULT hr = inner->RequestSample(nullptr);
        if (FAILED(hr)) {
            SrwLockGuard lk(_mtx);
            const int unissued = toIssue - i;
            _inFlight = (_inFlight > unissued) ? (_inFlight - unissued) : 0;
            if (!_shutdown && hr == MF_E_END_OF_STREAM && _ignoredWrapStarts == 0 && !_pendingExternalSeek) {
                _atEos = true;
                _inFlight = 0;
                parentForEos = _parent;
            }
            break;
        }
    }
    if (parentForEos) parentForEos->OnStreamReachedEos();
}

STDMETHODIMP LoopingMediaStream::Invoke(IMFAsyncResult* pRes) {
    if (!pRes) return S_OK;
    ComPtr<IUnknown> stateUnk;
    ComPtr<IMFMediaStream> eventInner;
    if (SUCCEEDED(pRes->GetState(&stateUnk)) && stateUnk) {
        stateUnk.As(&eventInner);
    }
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown) return S_OK;
        if (!eventInner) eventInner = _inner;
    }
    if (!eventInner) return S_OK;

    ComPtr<IMFMediaEvent> ev;
    if (FAILED(eventInner->EndGetEvent(pRes, &ev)) || !ev) return S_OK;
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown || _inner.Get() != eventInner.Get()) return S_OK;
    }

    MediaEventType met = MEUnknown;
    ev->GetType(&met);
    HRESULT status = S_OK;
    ev->GetStatus(&status);

    ComPtr<LoopingMediaSource> parentForEos;
    ComPtr<LoopingMediaSource> parentForWrapProgress;
    bool drainNow = false;

    if (met == MEMediaSample) {
        PROPVARIANT var{};
        PropVariantInit(&var);
        if (SUCCEEDED(ev->GetValue(&var)) && var.vt == VT_UNKNOWN && var.punkVal) {
            ComPtr<IMFSample> sample;
            if (SUCCEEDED(var.punkVal->QueryInterface(IID_PPV_ARGS(&sample))) && sample) {
                LONGLONG ts = 0, dur = 0;
                const bool hasTs = SUCCEEDED(sample->GetSampleTime(&ts));
                const bool hasSampleDur = SUCCEEDED(sample->GetSampleDuration(&dur)) && dur > 0;

                ComPtr<IUnknown> token;
                ComPtr<IMFMediaEventQueue> eq;
                bool dropAudioOverlap = false;
                bool staleWrapSample = false;
                {
                    SrwLockGuard lk(_mtx);
                    if (_inFlight > 0) --_inFlight;
                    if (_ignoredWrapStarts > 0 || _pendingExternalSeek) {
                        // A sample from the outgoing cycle or pre-seek position raced ahead of
                        // MEStreamStarted/MEStreamSeeked; discard it so it cannot inherit the new
                        // _cycleOffset, consume _clearNextDiscontinuity, or skew _lastEmittedEnd.
                        staleWrapSample = true;
                    } else {
                        if (!hasSampleDur) {
                            if (_defaultDur > 0) {
                                dur = _defaultDur;
                            } else {
                                if (hasTs && _lastRawPts >= 0 && ts > _lastRawPts && (ts - _lastRawPts) <= 2000000LL) {
                                    const LONGLONG delta = ts - _lastRawPts;
                                    _inferredDur = (_inferredDur == 0) ? delta : std::min(_inferredDur, delta);
                                }
                                dur = _inferredDur;
                            }
                        }
                        if (hasTs) _lastRawPts = ts;

                        if (hasTs && _measureCycle0) {
                            // Measure the true presentation span on cycle 0 so B-frame composition
                            // offsets and non-zero start timestamps wrap with 0-tick precision.
                            if (!_hasBounds) {
                                _minPts = ts;
                                _maxEndPts = ts + dur;
                                _hasBounds = true;
                            } else {
                                if (ts < _minPts) _minPts = ts;
                                if (ts + dur > _maxEndPts) _maxEndPts = ts + dur;
                            }
                        }
                        if (_clearNextDiscontinuity) {
                            _clearNextDiscontinuity = false;
                            sample->DeleteItem(MFSampleExtension_Discontinuity);
                        }
                        const LONGLONG outTs = hasTs ? (ts + _cycleOffset) : _lastEmittedEnd;
                        if (hasTs && _trimWrapAudioOverlap && outTs < _lastEmittedEnd) {
                            // Drop only the tiny AAC tail overlap immediately after a loop wrap so
                            // SAR never sees backwards timestamps, then emit all subsequent samples
                            // at exact ts + _cycleOffset (no cumulative 44.1 kHz drift or whole-cycle shift).
                            dropAudioOverlap = true;
                        } else {
                            if (hasTs) {
                                _trimWrapAudioOverlap = false;
                                if (_cycleOffset != 0) {
                                    sample->SetSampleTime(outTs);
                                    UINT64 dts = 0;
                                    if (SUCCEEDED(sample->GetUINT64(MFSampleExtension_DecodeTimestamp, &dts))) {
                                        const LONGLONG newDts = static_cast<LONGLONG>(dts) + _cycleOffset;
                                        if (newDts >= 0) {
                                            sample->SetUINT64(MFSampleExtension_DecodeTimestamp, static_cast<UINT64>(newDts));
                                        }
                                    }
                                }
                                if (!_hasEmitted || outTs + dur > _lastEmittedEnd) {
                                    _lastEmittedEnd = outTs + dur;
                                    _hasEmitted = true;
                                }
                            }
                            if (!_pendingTokens.empty()) {
                                token = std::move(_pendingTokens.front());
                                _pendingTokens.pop_front();
                            }
                            eq = _events;
                            if (!_isVideo && _parent && _parent->IsVideoWaitingForAudio()) {
                                parentForEos = _parent;
                            }
                        }
                    }
                }
                if (staleWrapSample) {
                    // Wait for the wrap's MEStreamStarted/MEStreamSeeked to drain parked tokens.
                } else if (dropAudioOverlap) {
                    drainNow = true;
                } else if (eq) {
                    if (token) sample->SetUnknown(MFSampleExtension_Token, token.Get());
                    else sample->DeleteItem(MFSampleExtension_Token);
                    eq->QueueEventParamUnk(MEMediaSample, GUID_NULL, status, sample.Get());
                }
            }
        }
        PropVariantClear(&var);
    } else if (met == MEEndOfStream) {
        {
            SrwLockGuard lk(_mtx);
            if (_ignoredWrapStarts == 0 && !_pendingExternalSeek) {
                _atEos = true;
                _inFlight = 0;
                parentForEos = _parent;
            }
        }
    } else if (met == MEStreamStarted || met == MEStreamSeeked) {
        bool swallowed = false;
        bool wrapFailed = false;
        LONGLONG offset = 0;
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_ignoredWrapStarts > 0) {
                _atEos = false;
                --_ignoredWrapStarts;
                swallowed = true;
                if (FAILED(status)) {
                    wrapFailed = true;
                    eq = _events;
                } else if (_ignoredWrapStarts == 0) {
                    drainNow = true;
                    parentForWrapProgress = _parent;
                }
            } else {
                if (met == MEStreamSeeked || _pendingExternalSeek) {
                    _atEos = false;
                }
                _pendingExternalSeek = false;
                offset = _cycleOffset;
                eq = _events;
                if (SUCCEEDED(status) && !_atEos) drainNow = true;
            }
        }
        if (wrapFailed && eq) {
            eq->QueueEventParamVar(MEError, GUID_NULL, status, nullptr);
        } else if (!swallowed && eq) {
            QueueEventWithShiftedTime(eq.Get(), ev.Get(), offset);
        }
    } else {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (!_shutdown) eq = _events;
        }
        if (eq) eq->QueueEvent(ev.Get());
    }

    if (parentForWrapProgress) parentForWrapProgress->OnWrapProgress();
    if (parentForEos) parentForEos->OnStreamReachedEos();
    if (drainNow) DrainPendingRequests();

    ComPtr<IMFMediaStream> nextInner;
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown || _inner.Get() != eventInner.Get()) return S_OK;
        nextInner = _inner;
    }
    nextInner->BeginGetEvent(this, nextInner.Get());
    return S_OK;
}

void LoopingMediaSource::OnWrapProgress() {
    ComPtr<IMFPresentationDescriptor> pd;
    GUID timeFormat = GUID_NULL;
    PROPVARIANT startPos{};
    PropVariantInit(&startPos);
    bool hasStartPos = false;
    bool runPending = false;
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown || HasActiveWrapLocked() || !_pendingExternalStart.active) return;
        pd = std::move(_pendingExternalStart.pd);
        timeFormat = _pendingExternalStart.timeFormat;
        hasStartPos = _pendingExternalStart.hasStartPos;
        if (hasStartPos) {
            startPos = _pendingExternalStart.startPos;
            PropVariantInit(&_pendingExternalStart.startPos);
        }
        _pendingExternalStart.Clear();
        runPending = true;
    }
    if (runPending) {
        const HRESULT hr = ExecuteExternalStart(pd.Get(), timeFormat, hasStartPos ? &startPos : nullptr);
        PropVariantClear(&startPos);
        if (FAILED(hr)) {
            ComPtr<IMFMediaEventQueue> eq;
            {
                SrwLockGuard lk(_mtx);
                if (!_shutdown) eq = _events;
            }
            if (eq) eq->QueueEventParamVar(MEError, GUID_NULL, hr, nullptr);
        }
    }
}

void LoopingMediaSource::OnStreamReachedEos() {
    ComPtr<IMFMediaSource> inner;
    ComPtr<IMFPresentationDescriptor> innerPd;
    ComPtr<IMFMediaEventQueue> errorEq;
    {
        SrwLockGuard lk(_mtx);
        if (_shutdown || HasActiveWrapLocked() || !_inner || !_innerPd) return;

        // Check whether all selected streams have reached EOS. If video already reached EOS and an
        // unusually long audio track lags > 200 ms past video's end, wrap immediately so mismatched
        // audio padding can never freeze the visual wallpaper loop.
        bool anySelected = false;
        bool videoAtEos = false;
        LONGLONG videoEnd = 0;
        for (const auto& s : _streams) {
            if (!s->IsSelected()) continue;
            anySelected = true;
            if (s->IsVideo()) {
                videoAtEos = s->IsAtEos();
                videoEnd = s->LastEmittedEnd();
                break;
            }
        }
        if (!anySelected) return;
        bool allReady = true;
        for (const auto& s : _streams) {
            if (!s->IsSelected() || s->IsAtEos()) continue;
            if (!s->IsVideo() && videoAtEos && s->LastEmittedEnd() >= videoEnd + 2000000LL) {
                continue;
            }
            allReady = false;
            break;
        }
        if (!allReady) {
            if (videoAtEos) _videoWaitingForAudio.store(true, std::memory_order_release);
            return;
        }
        _videoWaitingForAudio.store(false, std::memory_order_release);

        if (_cycleDuration == 0) {
            LONGLONG measured = 0;
            for (const auto& s : _streams) {
                if (s->IsSelected() && s->IsVideo() && s->HasBounds()) {
                    measured = s->MeasuredSpan();
                    break;
                }
            }
            _cycleDuration = (measured >= 2000000LL) ? measured : _pdDuration;
        }
        if (_cycleDuration <= 0) {
            errorEq = _events;
        } else {
            ++_cycleIndex;
            const LONGLONG nextOffset = _cycleIndex * _cycleDuration;
            ++_ignoredWrapStarts;
            for (auto& s : _streams) {
                if (s->IsSelected()) s->PrepareWrap(nextOffset);
            }
            inner = _inner;
            innerPd = _innerPd;
        }
    }

    if (errorEq) {
        errorEq->QueueEventParamVar(MEError, GUID_NULL, E_FAIL, nullptr);
        return;
    }
    PROPVARIANT zero{};
    PropVariantInit(&zero);
    zero.vt = VT_I8;
    zero.hVal.QuadPart = 0;
    const HRESULT hr = inner->Start(innerPd.Get(), &GUID_NULL, &zero);
    PropVariantClear(&zero);
    if (FAILED(hr)) {
        ComPtr<IMFMediaEventQueue> eq;
        {
            SrwLockGuard lk(_mtx);
            if (_ignoredWrapStarts > 0) --_ignoredWrapStarts;
            _pendingExternalStart.Clear();
            _videoWaitingForAudio.store(false, std::memory_order_release);
            for (auto& s : _streams) s->CancelWrap();
            eq = _events;
        }
        if (eq) eq->QueueEventParamVar(MEError, GUID_NULL, hr, nullptr);
    }
}

class SeamlessLoopExtension final : public ISeamlessLoopExtension {
public:
    void SetEnabled(bool enabled, uint32_t loadGen) noexcept override {
        _wrappedGen.store(0, std::memory_order_release);
        _activeGen.store(loadGen, std::memory_order_release);
        _enabled.store(enabled, std::memory_order_release);
    }
    bool WasWrappedForLoad(uint32_t loadGen) const noexcept override {
        return loadGen != 0 && _wrappedGen.load(std::memory_order_acquire) == loadGen;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineExtension)) {
            *ppv = static_cast<IMFMediaEngineExtension*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&_ref);
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP CanPlayType(BOOL, BSTR, MF_MEDIA_ENGINE_CANPLAY* result) override {
        if (!result) return E_POINTER;
        *result = MF_MEDIA_ENGINE_CANPLAY_NOT_SUPPORTED;
        return S_OK;
    }

    STDMETHODIMP BeginCreateObject(BSTR bstrURL, IMFByteStream* pByteStream, MF_OBJECT_TYPE type,
                                   IUnknown** ppCancel, IMFAsyncCallback* pCallback, IUnknown* punkState) override {
        if (ppCancel) *ppCancel = nullptr;
        const uint32_t loadGen = _activeGen.load(std::memory_order_acquire);
        if (!_enabled.load(std::memory_order_acquire) || type != MF_OBJECT_MEDIASOURCE || !pCallback ||
            (!bstrURL && !pByteStream)) {
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }

        const auto createResolver = ResolveMFCreateSourceResolver();
        if (!createResolver) return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        ComPtr<IMFSourceResolver> resolver;
        if (FAILED(createResolver(&resolver)) || !resolver) return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        MF_OBJECT_TYPE objType = MF_OBJECT_INVALID;
        ComPtr<IUnknown> unk;
        constexpr DWORD kFlags = MF_RESOLUTION_MEDIASOURCE | MF_RESOLUTION_READ;
        HRESULT hr = pByteStream
            ? resolver->CreateObjectFromByteStream(pByteStream, bstrURL, kFlags, nullptr, &objType, &unk)
            : resolver->CreateObjectFromURL(bstrURL, kFlags, nullptr, &objType, &unk);
        if (FAILED(hr) || !unk) return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        ComPtr<IMFMediaSource> inner;
        if (FAILED(unk.As(&inner)) || !inner) return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        DWORD chars = 0;
        ComPtr<IUnknown> resultObj = inner;
        bool wrapped = false;
        if (SUCCEEDED(inner->GetCharacteristics(&chars)) &&
            (chars & MFMEDIASOURCE_CAN_SEEK) != 0 &&
            (chars & MFMEDIASOURCE_IS_LIVE) == 0) {
            ComPtr<LoopingMediaSource> wrapper;
            wrapper.Attach(new (std::nothrow) LoopingMediaSource(inner.Get()));
            if (wrapper && SUCCEEDED(wrapper->Init())) {
                resultObj = static_cast<IMFMediaSource*>(wrapper.Get());
                wrapped = true;
            } else if (wrapper) {
                wrapper->Shutdown();
            }
        }
        if (wrapped && _activeGen.load(std::memory_order_acquire) == loadGen) {
            _wrappedGen.store(loadGen, std::memory_order_release);
        }

        ComPtr<IMFAsyncResult> asyncRes;
        hr = MFCreateAsyncResult(resultObj.Get(), pCallback, punkState, &asyncRes);
        if (SUCCEEDED(hr)) {
            asyncRes->SetStatus(S_OK);
            hr = MFInvokeCallback(asyncRes.Get());
        }
        if (FAILED(hr)) {
            if (wrapped) {
                ComPtr<IMFMediaSource> src;
                if (SUCCEEDED(resultObj.As(&src)) && src) src->Shutdown();
            } else {
                inner->Shutdown();
            }
            return hr;
        }
        return S_OK;
    }

    STDMETHODIMP CancelObjectCreation(IUnknown*) override { return E_FAIL; }

    STDMETHODIMP EndCreateObject(IMFAsyncResult* pResult, IUnknown** ppObject) override {
        if (!pResult || !ppObject) return E_POINTER;
        const HRESULT hr = pResult->GetStatus();
        if (FAILED(hr)) return hr;
        return pResult->GetObject(ppObject);
    }

private:
    LONG _ref = 1;
    std::atomic<bool> _enabled{ true };
    std::atomic<uint32_t> _activeGen{ 0 };
    std::atomic<uint32_t> _wrappedGen{ 0 };
};

} // namespace

ComPtr<ISeamlessLoopExtension> CreateSeamlessLoopExtension() {
    ComPtr<ISeamlessLoopExtension> ext;
    ext.Attach(new (std::nothrow) SeamlessLoopExtension());
    return ext;
}

} // namespace leapaper
