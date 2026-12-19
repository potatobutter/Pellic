#include "ui/ole_drag_drop.h"

#include <ole2.h>

#include <algorithm>
#include <cstring>
#include <new>

#include "core/file_drop.h"

namespace pellic {

namespace {

class FormatEtcEnumerator final : public IEnumFORMATETC {
public:
    explicit FormatEtcEnumerator(std::vector<FORMATETC> formats, size_t index = 0)
        : formats_(std::move(formats)), index_(index) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *ppvObject = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(::InterlockedIncrement(&refCount_));
    }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG next = ::InterlockedDecrement(&refCount_);
        if (next == 0) {
            delete this;
        }
        return static_cast<ULONG>(next);
    }

    // IEnumFORMATETC
    STDMETHODIMP Next(ULONG celt, FORMATETC* rgelt, ULONG* pceltFetched) override {
        if (!rgelt) {
            return E_INVALIDARG;
        }
        if (celt > 1 && !pceltFetched) {
            return E_INVALIDARG;
        }

        ULONG fetched = 0;
        while (fetched < celt && index_ < formats_.size()) {
            rgelt[fetched] = formats_[index_];
            rgelt[fetched].ptd = nullptr;
            ++fetched;
            ++index_;
        }

        if (pceltFetched) {
            *pceltFetched = fetched;
        }
        return (fetched == celt) ? S_OK : S_FALSE;
    }

    STDMETHODIMP Skip(ULONG celt) override {
        const size_t remaining = formats_.size() - index_;
        if (static_cast<size_t>(celt) > remaining) {
            index_ = formats_.size();
            return S_FALSE;
        }
        index_ += static_cast<size_t>(celt);
        return S_OK;
    }

    STDMETHODIMP Reset() override {
        index_ = 0;
        return S_OK;
    }

    STDMETHODIMP Clone(IEnumFORMATETC** ppenum) override {
        if (!ppenum) {
            return E_POINTER;
        }
        *ppenum = new (std::nothrow) FormatEtcEnumerator(formats_, index_);
        return (*ppenum != nullptr) ? S_OK : E_OUTOFMEMORY;
    }

private:
    ~FormatEtcEnumerator() = default;

    LONG refCount_ = 1;
    std::vector<FORMATETC> formats_;
    size_t index_ = 0;
};

class FileDropDataObject final : public IDataObject {
public:
    explicit FileDropDataObject(std::vector<std::wstring> filePaths)
        : filePaths_(std::move(filePaths)) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppvObject = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(::InterlockedIncrement(&refCount_));
    }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG next = ::InterlockedDecrement(&refCount_);
        if (next == 0) {
            delete this;
        }
        return static_cast<ULONG>(next);
    }

    // IDataObject
    STDMETHODIMP GetData(FORMATETC* pformatetcIn, STGMEDIUM* pmedium) override {
        if (!pformatetcIn || !pmedium) {
            return E_INVALIDARG;
        }
        std::memset(pmedium, 0, sizeof(STGMEDIUM));

        const HRESULT qhr = QueryGetData(pformatetcIn);
        if (FAILED(qhr)) {
            return qhr;
        }

        auto files = CreateFileDrop(filePaths_);
        if (!files) {
            return E_OUTOFMEMORY;
        }

        pmedium->tymed = TYMED_HGLOBAL;
        pmedium->hGlobal = files.release();
        pmedium->pUnkForRelease = nullptr;
        return S_OK;
    }

    STDMETHODIMP GetDataHere(FORMATETC* /*pformatetc*/, STGMEDIUM* /*pmedium*/) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP QueryGetData(FORMATETC* pformatetc) override {
        if (!pformatetc) {
            return E_INVALIDARG;
        }
        if (pformatetc->cfFormat != CF_HDROP) {
            return DV_E_FORMATETC;
        }
        if ((pformatetc->dwAspect & DVASPECT_CONTENT) == 0) {
            return DV_E_DVASPECT;
        }
        if ((pformatetc->tymed & TYMED_HGLOBAL) == 0) {
            return DV_E_TYMED;
        }
        return S_OK;
    }

    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC* pformatectIn, FORMATETC* pformatetcOut) override {
        if (!pformatetcOut) {
            return E_INVALIDARG;
        }
        if (pformatectIn) {
            *pformatetcOut = *pformatectIn;
        } else {
            std::memset(pformatetcOut, 0, sizeof(FORMATETC));
        }
        pformatetcOut->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    STDMETHODIMP SetData(FORMATETC* /*pformatetc*/, STGMEDIUM* /*pmedium*/, BOOL /*fRelease*/) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppenumFormatEtc) override {
        if (!ppenumFormatEtc) {
            return E_POINTER;
        }
        *ppenumFormatEtc = nullptr;
        if (dwDirection != DATADIR_GET) {
            return E_NOTIMPL;
        }

        FORMATETC fmt{};
        fmt.cfFormat = CF_HDROP;
        fmt.ptd = nullptr;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;

        *ppenumFormatEtc = new (std::nothrow) FormatEtcEnumerator({fmt});
        return (*ppenumFormatEtc != nullptr) ? S_OK : E_OUTOFMEMORY;
    }

    STDMETHODIMP DAdvise(
        FORMATETC* /*pformatetc*/,
        DWORD /*advf*/,
        IAdviseSink* /*pAdvSink*/,
        DWORD* /*pdwConnection*/) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    STDMETHODIMP DUnadvise(DWORD /*dwConnection*/) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    STDMETHODIMP EnumDAdvise(IEnumSTATDATA** /*ppenumAdvise*/) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    ~FileDropDataObject() = default;

    LONG refCount_ = 1;
    std::vector<std::wstring> filePaths_;
};

class FileDropSource final : public IDropSource {
public:
    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppvObject = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(::InterlockedIncrement(&refCount_));
    }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG next = ::InterlockedDecrement(&refCount_);
        if (next == 0) {
            delete this;
        }
        return static_cast<ULONG>(next);
    }

    // IDropSource
    STDMETHODIMP QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) {
            return DRAGDROP_S_CANCEL;
        }
        if ((grfKeyState & (MK_LBUTTON | MK_RBUTTON)) == 0) {
            return DRAGDROP_S_DROP;
        }
        return S_OK;
    }

    STDMETHODIMP GiveFeedback(DWORD /*dwEffect*/) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    ~FileDropSource() = default;

    LONG refCount_ = 1;
};

}  // namespace

HRESULT CreateFileDropDataObject(
    const std::vector<std::wstring>& filePaths,
    IDataObject** outDataObject) {
    if (!outDataObject) {
        return E_POINTER;
    }
    *outDataObject = nullptr;

    bool hasNonEmpty = false;
    for (const auto& p : filePaths) {
        if (!p.empty()) {
            hasNonEmpty = true;
            break;
        }
    }
    if (!hasNonEmpty) {
        return E_INVALIDARG;
    }

    auto* obj = new (std::nothrow) FileDropDataObject(filePaths);
    if (!obj) {
        return E_OUTOFMEMORY;
    }
    *outDataObject = obj;
    return S_OK;
}

HRESULT StartFileDragDrop(
    const std::vector<std::wstring>& filePaths,
    DWORD* outEffect) {
    IDataObject* dataObj = nullptr;
    HRESULT hr = CreateFileDropDataObject(filePaths, &dataObj);
    if (FAILED(hr)) {
        return hr;
    }

    auto* dropSource = new (std::nothrow) FileDropSource();
    if (!dropSource) {
        dataObj->Release();
        return E_OUTOFMEMORY;
    }

    DWORD effect = DROPEFFECT_NONE;
    hr = ::DoDragDrop(dataObj, dropSource, DROPEFFECT_COPY, &effect);
    if (outEffect) {
        *outEffect = effect;
    }

    dropSource->Release();
    dataObj->Release();
    return hr;
}

}  // namespace pellic
