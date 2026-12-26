// SPDX-License-Identifier: Apache-2.0
// Text input through the Text Services Framework (docs/ui.md §5.3). The document that text services
// edit holds only what the application has not taken yet: the composition, or text inserted without
// one until the lock on the document ends.
#include "win32_tsf.hpp"

#include "win32_text.hpp"

#include <olectl.h>
#include <textstor.h>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <utility>

namespace kagami::platform::detail {

using Microsoft::WRL::ComPtr;

namespace {

constexpr TsViewCookie kView = 1;

} // namespace

// COM interfaces have no virtual destructor by design: Release() deletes the complete object.
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif
class TextStore final : public ITextStoreACP, public ITfContextOwnerCompositionSink {
public:
    explicit TextStore(HWND window) : window_(window) {}
    TextStore(const TextStore&) = delete;
    TextStore& operator=(const TextStore&) = delete;
    TextStore(TextStore&&) = delete;
    TextStore& operator=(TextStore&&) = delete;

    /// While inactive, whatever text services write is dropped.
    void setActive(bool active) {
        active_ = active;
        if (!active) {
            composition_.Reset();
            settle();
        }
    }

    void setCursorRect(const TextInputRect& rect) {
        if (rect != cursorRect_) {
            cursorRect_ = rect;
            layoutChanged();
        }
    }

    void layoutChanged() {
        if (sink_ && (sinkMask_ & TS_AS_LAYOUT_CHANGE) != 0) {
            sink_->OnLayoutChange(TS_LC_CHANGE, kView);
        }
    }

    [[nodiscard]] std::vector<TextInputEvent> takeChanges() { return std::exchange(changes_, {}); }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (id == __uuidof(IUnknown) || id == __uuidof(ITextStoreACP)) {
            *object = static_cast<ITextStoreACP*>(this);
        } else if (id == __uuidof(ITfContextOwnerCompositionSink)) {
            *object = static_cast<ITfContextOwnerCompositionSink*>(this);
        } else {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (left == 0) {
            delete this;
        }
        return left;
    }

    // ITextStoreACP: the sink and the lock
    HRESULT STDMETHODCALLTYPE AdviseSink(REFIID id, IUnknown* unknown, DWORD mask) override {
        if (unknown == nullptr || id != __uuidof(ITextStoreACPSink)) {
            return E_INVALIDARG;
        }
        ComPtr<ITextStoreACPSink> sink;
        if (FAILED(unknown->QueryInterface(IID_PPV_ARGS(&sink)))) {
            return E_NOINTERFACE;
        }
        if (sink_ && sink_ != sink) {
            return CONNECT_E_ADVISELIMIT;
        }
        sink_ = std::move(sink);
        sinkMask_ = mask;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE UnadviseSink(IUnknown* unknown) override {
        ComPtr<ITextStoreACPSink> sink;
        if (unknown == nullptr || FAILED(unknown->QueryInterface(IID_PPV_ARGS(&sink))) || !sink_ ||
            sink != sink_) {
            return CONNECT_E_NOCONNECTION;
        }
        sink_.Reset();
        sinkMask_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RequestLock(DWORD flags, HRESULT* session) override {
        if (session == nullptr) {
            return E_INVALIDARG;
        }
        if (!sink_) {
            return E_UNEXPECTED;
        }
        if (lock_ != 0) {
            if ((flags & TS_LF_SYNC) != 0) {
                *session = TS_E_SYNCHRONOUS;
                return S_OK;
            }
            queuedLocks_.push_back(flags & TS_LF_READWRITE);
            *session = TS_S_ASYNC;
            return S_OK;
        }
        // The sink may be replaced, and the last reference to this released, from inside a lock.
        const ComPtr<TextStore> self(this);
        const ComPtr<ITextStoreACPSink> sink = sink_;
        lock_ = flags & TS_LF_READWRITE;
        *session = sink->OnLockGranted(lock_);
        while (!queuedLocks_.empty()) {
            lock_ = queuedLocks_.front();
            queuedLocks_.pop_front();
            sink->OnLockGranted(lock_);
        }
        lock_ = 0;
        settle();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetStatus(TS_STATUS* status) override {
        if (status == nullptr) {
            return E_INVALIDARG;
        }
        status->dwDynamicFlags = 0;
        status->dwStaticFlags = TS_SS_TRANSITORY | TS_SS_NOHIDDENTEXT;
        return S_OK;
    }

    // ITextStoreACP: text and selection
    HRESULT STDMETHODCALLTYPE QueryInsert(LONG start, LONG end, ULONG, LONG* resultStart,
                                          LONG* resultEnd) override {
        if (resultStart == nullptr || resultEnd == nullptr || !isRange(start, end)) {
            return E_INVALIDARG;
        }
        *resultStart = start;
        *resultEnd = end;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSelection(ULONG index, ULONG count, TS_SELECTION_ACP* selection,
                                           ULONG* fetched) override {
        if (selection == nullptr || fetched == nullptr) {
            return E_INVALIDARG;
        }
        *fetched = 0;
        if (!canRead()) {
            return TS_E_NOLOCK;
        }
        if (index != 0 && index != TS_DEFAULT_SELECTION) {
            return TS_E_NOSELECTION;
        }
        if (count > 0) {
            *selection = selection_;
            *fetched = 1;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSelection(ULONG count,
                                           const TS_SELECTION_ACP* selection) override {
        if (count != 1 || selection == nullptr) {
            return E_INVALIDARG;
        }
        if (!canWrite()) {
            return TS_E_NOLOCK;
        }
        if (!isRange(selection->acpStart, selection->acpEnd)) {
            return TS_E_INVALIDPOS;
        }
        selection_ = *selection;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetText(LONG start, LONG end, WCHAR* text, ULONG capacity,
                                      ULONG* copied, TS_RUNINFO* runs, ULONG runCapacity,
                                      ULONG* runCount, LONG* next) override {
        if (copied == nullptr || runCount == nullptr || next == nullptr) {
            return E_INVALIDARG;
        }
        *copied = 0;
        *runCount = 0;
        *next = start;
        if (!canRead()) {
            return TS_E_NOLOCK;
        }
        const LONG last = end == -1 ? size() : end;
        if (!isRange(start, last)) {
            return TS_E_INVALIDPOS;
        }
        auto count = static_cast<ULONG>(last - start);
        if (text != nullptr && capacity > 0) {
            count = std::min(count, capacity);
            text_.copy(text, count, static_cast<std::size_t>(start));
            *copied = count;
        }
        if (runs != nullptr && runCapacity > 0 && count > 0) {
            *runs = {.uCount = count, .type = TS_RT_PLAIN};
            *runCount = 1;
        }
        *next = start + static_cast<LONG>(count);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetText(DWORD, LONG start, LONG end, const WCHAR* text, ULONG count,
                                      TS_TEXTCHANGE* change) override {
        if (change == nullptr || (text == nullptr && count > 0)) {
            return E_INVALIDARG;
        }
        if (!canWrite()) {
            return TS_E_NOLOCK;
        }
        if (!isRange(start, end)) {
            return TS_E_INVALIDPOS;
        }
        if (start < committed_) {
            return TS_E_READONLY; // The application has this part already.
        }
        replace(start, end, text, count, *change);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE InsertTextAtSelection(DWORD flags, const WCHAR* text, ULONG count,
                                                    LONG* start, LONG* end,
                                                    TS_TEXTCHANGE* change) override {
        const bool queryOnly = (flags & TS_IAS_QUERYONLY) != 0;
        const bool noQuery = (flags & TS_IAS_NOQUERY) != 0;
        if ((!noQuery && (start == nullptr || end == nullptr)) ||
            (!queryOnly && (change == nullptr || (text == nullptr && count > 0)))) {
            return E_INVALIDARG;
        }
        if (queryOnly ? !canRead() : !canWrite()) {
            return TS_E_NOLOCK;
        }
        LONG first = selection_.acpStart;
        LONG last = selection_.acpEnd;
        if (!queryOnly) {
            first = std::max(first, committed_);
            replace(first, std::max(last, first), text, count, *change);
            last = first + static_cast<LONG>(count);
        }
        if (!noQuery) {
            *start = first;
            *end = last;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetEndACP(LONG* end) override {
        if (end == nullptr) {
            return E_INVALIDARG;
        }
        if (!canRead()) {
            return TS_E_NOLOCK;
        }
        *end = size();
        return S_OK;
    }

    // ITextStoreACP: embedded objects and formats; there are none
    HRESULT STDMETHODCALLTYPE GetFormattedText(LONG, LONG, IDataObject**) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetEmbedded(LONG, REFGUID, REFIID, IUnknown**) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE QueryInsertEmbedded(const GUID*, const FORMATETC*,
                                                  BOOL* insertable) override {
        if (insertable == nullptr) {
            return E_INVALIDARG;
        }
        *insertable = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE InsertEmbedded(DWORD, LONG, LONG, IDataObject*,
                                             TS_TEXTCHANGE*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE InsertEmbeddedAtSelection(DWORD, IDataObject*, LONG*, LONG*,
                                                        TS_TEXTCHANGE*) override {
        return E_NOTIMPL;
    }

    // ITextStoreACP: attributes; none is supported
    HRESULT STDMETHODCALLTYPE RequestSupportedAttrs(DWORD, ULONG, const TS_ATTRID*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RequestAttrsAtPosition(LONG, ULONG, const TS_ATTRID*,
                                                     DWORD) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RequestAttrsTransitioningAtPosition(LONG, ULONG, const TS_ATTRID*,
                                                                  DWORD) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindNextAttrTransition(LONG, LONG, ULONG, const TS_ATTRID*, DWORD,
                                                     LONG* next, BOOL* found,
                                                     LONG* offset) override {
        if (next == nullptr || found == nullptr || offset == nullptr) {
            return E_INVALIDARG;
        }
        *next = 0;
        *found = FALSE;
        *offset = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RetrieveRequestedAttrs(ULONG, TS_ATTRVAL*, ULONG* fetched) override {
        if (fetched == nullptr) {
            return E_INVALIDARG;
        }
        *fetched = 0;
        return S_OK;
    }

    // ITextStoreACP: the view, in screen coordinates
    HRESULT STDMETHODCALLTYPE GetActiveView(TsViewCookie* view) override {
        if (view == nullptr) {
            return E_INVALIDARG;
        }
        *view = kView;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetACPFromPoint(TsViewCookie, const POINT*, DWORD, LONG*) override {
        return E_NOTIMPL;
    }
    /// The application lays the text out and reports only its cursor, so every range is there.
    HRESULT STDMETHODCALLTYPE GetTextExt(TsViewCookie view, LONG start, LONG end, RECT* rect,
                                         BOOL* clipped) override {
        if (view != kView || rect == nullptr || clipped == nullptr) {
            return E_INVALIDARG;
        }
        if (!canRead()) {
            return TS_E_NOLOCK;
        }
        if (!isRange(start, end)) {
            return TS_E_INVALIDPOS;
        }
        *rect = toScreen({cursorRect_.x, cursorRect_.y, cursorRect_.x + cursorRect_.width,
                          cursorRect_.y + cursorRect_.height});
        *clipped = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetScreenExt(TsViewCookie view, RECT* rect) override {
        if (view != kView || rect == nullptr) {
            return E_INVALIDARG;
        }
        RECT client{};
        GetClientRect(window_, &client);
        *rect = toScreen(client);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetWnd(TsViewCookie view, HWND* window) override {
        if (view != kView || window == nullptr) {
            return E_INVALIDARG;
        }
        *window = window_;
        return S_OK;
    }

    // ITfContextOwnerCompositionSink
    HRESULT STDMETHODCALLTYPE OnStartComposition(ITfCompositionView* composition,
                                                 BOOL* accepted) override {
        if (accepted == nullptr) {
            return E_INVALIDARG;
        }
        *accepted = active_ && !composition_ ? TRUE : FALSE;
        if (*accepted != FALSE) {
            composition_ = composition;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnUpdateComposition(ITfCompositionView*, ITfRange*) override {
        return S_OK; // settle() asks for the range.
    }
    HRESULT STDMETHODCALLTYPE OnEndComposition(ITfCompositionView*) override {
        composition_.Reset();
        if (lock_ == 0) {
            settle();
        }
        return S_OK;
    }

private:
    ~TextStore() = default;

    [[nodiscard]] bool canRead() const { return (lock_ & TS_LF_READ) != 0; }
    [[nodiscard]] bool canWrite() const { return (lock_ & TS_LF_READWRITE) == TS_LF_READWRITE; }
    [[nodiscard]] LONG size() const { return static_cast<LONG>(text_.size()); }
    [[nodiscard]] bool isRange(LONG start, LONG end) const {
        return 0 <= start && start <= end && end <= size();
    }

    [[nodiscard]] RECT toScreen(const RECT& client) const {
        POINT corners[2] = {{client.left, client.top}, {client.right, client.bottom}};
        MapWindowPoints(window_, nullptr, corners, 2);
        return {corners[0].x, corners[0].y, corners[1].x, corners[1].y};
    }

    void replace(LONG start, LONG end, const WCHAR* text, ULONG count, TS_TEXTCHANGE& change) {
        text_.replace(static_cast<std::size_t>(start), static_cast<std::size_t>(end - start),
                      std::wstring_view(text, count));
        const LONG newEnd = start + static_cast<LONG>(count);
        change = {.acpStart = start, .acpOldEnd = end, .acpNewEnd = newEnd};
        selection_ = {.acpStart = newEnd,
                      .acpEnd = newEnd,
                      .style = {.ase = TS_AE_END, .fInterimChar = FALSE}};
    }

    /// Where the composition begins; the end of the text if there is none.
    [[nodiscard]] LONG compositionStart() const {
        ComPtr<ITfRange> range;
        ComPtr<ITfRangeACP> positions;
        LONG start = 0;
        LONG length = 0;
        if (!composition_ || FAILED(composition_->GetRange(&range)) || !range ||
            FAILED(range.As(&positions)) || FAILED(positions->GetExtent(&start, &length))) {
            return size();
        }
        return std::clamp(start, committed_, size());
    }

    /// Hands over what changed while the document was locked. Text before the composition is final.
    void settle() {
        const LONG start = compositionStart();
        if (active_) {
            const std::wstring_view text = text_;
            const auto fixed = text.substr(static_cast<std::size_t>(committed_),
                                           static_cast<std::size_t>(start - committed_));
            if (!fixed.empty()) {
                changes_.push_back({Commit{narrow(fixed)}});
            }
            showPreedit(text.substr(static_cast<std::size_t>(start)), start, !fixed.empty());
        } else {
            showPreedit({}, 0, false);
        }
        committed_ = start;
        if (composition_ || text_.empty()) {
            return;
        }
        // Start over with an empty document. A sink may ask for a lock from these calls.
        const TS_TEXTCHANGE change{.acpStart = 0, .acpOldEnd = size(), .acpNewEnd = 0};
        text_.clear();
        committed_ = 0;
        selection_ = kEmptySelection;
        const ComPtr<ITextStoreACPSink> sink = sink_;
        if (sink && (sinkMask_ & TS_AS_TEXT_CHANGE) != 0) {
            sink->OnTextChange(0, &change);
        }
        if (sink && (sinkMask_ & TS_AS_SEL_CHANGE) != 0) {
            sink->OnSelectionChange();
        }
    }

    /// `text` begins at `start` of the document. `committed`: a Commit was just reported.
    void showPreedit(std::wstring_view text, LONG start, bool committed) {
        Preedit preedit;
        if (!text.empty()) {
            preedit = {.utf8 = narrow(text),
                       .cursorBegin = utf8Cursor(text, std::max(selection_.acpStart - start, 0L)),
                       .cursorEnd = utf8Cursor(text, std::max(selection_.acpEnd - start, 0L))};
        }
        const bool same = preedit.utf8 == shown_.utf8 &&
                          preedit.cursorBegin == shown_.cursorBegin &&
                          preedit.cursorEnd == shown_.cursorEnd;
        if (same && (!committed || preedit.utf8.empty())) {
            return;
        }
        shown_ = preedit;
        changes_.push_back({std::move(preedit)});
    }

    static constexpr TS_SELECTION_ACP kEmptySelection{
        .acpStart = 0, .acpEnd = 0, .style = {.ase = TS_AE_END, .fInterimChar = FALSE}};

    ULONG references_ = 0;
    HWND window_;
    bool active_ = false;
    TextInputRect cursorRect_;
    ComPtr<ITextStoreACPSink> sink_;
    DWORD sinkMask_ = 0;
    DWORD lock_ = 0; ///< TS_LF_READ or TS_LF_READWRITE while a lock is held.
    std::deque<DWORD> queuedLocks_;
    std::wstring text_;
    LONG committed_ = 0; ///< Text before this was reported; it stays until the composition ends.
    TS_SELECTION_ACP selection_ = kEmptySelection;
    ComPtr<ITfCompositionView> composition_;
    Preedit shown_; ///< The last one reported.
    std::vector<TextInputEvent> changes_;
};
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

TextServices::TextServices(HWND window) : window_(window) {}

std::unique_ptr<TextServices> TextServices::create(HWND window) {
    std::unique_ptr<TextServices> services(new TextServices(window));
    if (!services->initialize()) {
        return nullptr;
    }
    return services;
}

bool TextServices::initialize() {
    // Fails if the application made this a multithreaded apartment, where the framework cannot run.
    comInitialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    if (!comInitialized_ ||
        FAILED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&manager_)))) {
        return false;
    }
    TfClientId client = 0;
    activated_ = SUCCEEDED(manager_->Activate(&client));
    if (!activated_ || FAILED(manager_->CreateDocumentMgr(&document_)) ||
        FAILED(manager_->CreateDocumentMgr(&empty_))) {
        return false;
    }
    store_ = new TextStore(window_);
    TfEditCookie cookie = 0;
    return SUCCEEDED(document_->CreateContext(client, 0, static_cast<ITextStoreACP*>(store_.Get()),
                                              &context_, &cookie)) &&
           SUCCEEDED(document_->Push(context_.Get()));
}

TextServices::~TextServices() {
    if (context_) {
        setActive(false);
        document_->Pop(TF_POPF_ALL);
        ComPtr<ITfDocumentMgr> previous;
        manager_->AssociateFocus(window_, nullptr, &previous);
    }
    context_.Reset();
    document_.Reset();
    empty_.Reset();
    store_.Reset();
    if (activated_) {
        manager_->Deactivate();
    }
    manager_.Reset();
    if (comInitialized_) {
        CoUninitialize();
    }
}

void TextServices::setActive(bool active) {
    store_->setActive(active);
    if (!active) {
        ComPtr<ITfContextOwnerCompositionServices> compositions;
        if (SUCCEEDED(context_.As(&compositions))) {
            compositions->TerminateComposition(nullptr);
        }
    }
    active_ = active;
    // Also moves the focus of the framework if the window has the keyboard focus now.
    ComPtr<ITfDocumentMgr> previous;
    manager_->AssociateFocus(window_, active ? document_.Get() : empty_.Get(), &previous);
}

void TextServices::focusGained() {
    manager_->SetFocus(active_ ? document_.Get() : empty_.Get());
}

void TextServices::setCursorRect(const TextInputRect& rect) {
    store_->setCursorRect(rect);
}

void TextServices::windowMoved() {
    store_->layoutChanged();
}

std::vector<TextInputEvent> TextServices::takeChanges() {
    return store_->takeChanges();
}

} // namespace kagami::platform::detail
