//////////////////////////////////////////////////////////////////////
// THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// THE IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A
// PARTICULAR PURPOSE.
//
// Copyright (c) Microsoft Corporation. All rights reserved

//////////////////////////////////////////////////////////////////////

#pragma once

//////////////////////////////////////////////////////////////////////

void clear_drop_tip(IDataObject *pdtobj);
void set_drop_tip(IDataObject *pdtobj, DROPIMAGETYPE type, PCWSTR pszMsg, PCWSTR pszInsert);
HRESULT set_blob(IDataObject *pdtobj, CLIPFORMAT cf, const void *pvBlob, UINT cbBlob);
CLIPFORMAT get_clipboard_format(CLIPFORMAT *pcf, PCWSTR pszForamt);
HRESULT create_shell_item_from_object(IUnknown *punk, REFIID riid, void **ppv);

//////////////////////////////////////////////////////////////////////
// COM helpers

//////////////////////////////////////////////////////////////////////

class CDragDropHelper : public IDropTarget
{
public:
    // constructors can't fail (no exceptions) so all the work is in InitializeDragDropHelper
    CDragDropHelper() = default;

    CDragDropHelper(CDragDropHelper const &) = delete;
    CDragDropHelper &operator=(CDragDropHelper const &) = delete;

    virtual ~CDragDropHelper()
    {
        TerminateDragDropHelper();
    }

    void SetDropTipTemplate(PCWSTR pszDropTipTemplate)
    {
        _pszDropTipTemplate = pszDropTipTemplate;
    }

    // OLE must be initialized (OleInitialize) on this thread first
    void InitializeDragDropHelper(HWND hwnd,
                                  DROPIMAGETYPE dropImageType = DROPIMAGE_COPY,
                                  PCWSTR pszDropTipTemplate = L"View")
    {
        _dropImageType = dropImageType;
        _pszDropTipTemplate = pszDropTipTemplate;

        if(_pdth == NULL) {
            // optional, just for the drag image and drop tip
            (void)CoCreateInstance(CLSID_DragDropHelper, NULL, CLSCTX_INPROC, IID_PPV_ARGS(&_pdth));
        }

        HRESULT hr = RegisterDragDrop(hwnd, this);
        if(FAILED(hr)) {
            imageview::log_win32_error(L"RegisterDragDrop failed", static_cast<DWORD>(hr));
        } else {
            _hwndRegistered = hwnd;
        }
    }

    // call before the window is destroyed
    void TerminateDragDropHelper()
    {
        if(_hwndRegistered) {
            RevokeDragDrop(_hwndRegistered);
            _hwndRegistered = NULL;
        }
        SafeRelease(&_pdtobj);
        SafeRelease(&_pdth);
    }

    HRESULT GetDragDropHelper(REFIID riid, void **ppv)
    {
        *ppv = NULL;
        return _pdth ? _pdth->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }

    // direct access to the data object, if you don't want to use the shell item array
    IDataObject *GetDataObject()
    {
        return _pdtobj;
    }

    // IDropTarget

    IFACEMETHODIMP DragEnter(IDataObject *pdtobj, DWORD /* grfKeyState */, POINTL pt, DWORD *pdwEffect)
    {
        if(pdwEffect == NULL) {
            return E_INVALIDARG;
        }
        SetInterface(&_pdtobj, pdtobj);

        // we only ever read the data: never report MOVE, or the source may delete the original
        _effect = CanAccept(pdtobj) ? ChooseEffect(*pdwEffect) : DROPEFFECT_NONE;
        *pdwEffect = _effect;

        if(_pdth) {
            POINT ptT = { pt.x, pt.y };
            _pdth->DragEnter(_hwndRegistered, pdtobj, &ptT, *pdwEffect);
        }

        if(_effect != DROPEFFECT_NONE) {
            IShellItem *psi;
            HRESULT hr = create_shell_item_from_object(pdtobj, IID_PPV_ARGS(&psi));
            if(SUCCEEDED(hr)) {
                PWSTR pszName;
                hr = psi->GetDisplayName(SIGDN_NORMALDISPLAY, &pszName);
                if(SUCCEEDED(hr)) {
                    set_drop_tip(pdtobj, _dropImageType, _pszDropTipTemplate ? _pszDropTipTemplate : L"%1", pszName);
                    CoTaskMemFree(pszName);
                }
                psi->Release();
            }
        }
        return S_OK;
    }

    IFACEMETHODIMP DragOver(DWORD /* grfKeyState */, POINTL pt, DWORD *pdwEffect)
    {
        if(pdwEffect == NULL) {
            return E_INVALIDARG;
        }
        *pdwEffect = _effect != DROPEFFECT_NONE ? ChooseEffect(*pdwEffect) : DROPEFFECT_NONE;
        if(_pdth) {
            POINT ptT = { pt.x, pt.y };
            _pdth->DragOver(&ptT, *pdwEffect);
        }
        return S_OK;
    }

    IFACEMETHODIMP DragLeave()
    {
        if(_pdth) {
            _pdth->DragLeave();
        }
        if(_pdtobj != null) {
            clear_drop_tip(_pdtobj);
            SafeRelease(&_pdtobj);
        }
        _effect = DROPEFFECT_NONE;
        return S_OK;
    }

    IFACEMETHODIMP Drop(IDataObject *pdtobj, DWORD grfKeyState, POINTL pt, DWORD *pdwEffect)
    {
        if(pdwEffect == NULL) {
            return E_INVALIDARG;
        }
        *pdwEffect = CanAccept(pdtobj) ? ChooseEffect(*pdwEffect) : DROPEFFECT_NONE;

        if(_pdth) {
            POINT ptT = { pt.x, pt.y };
            _pdth->Drop(pdtobj, &ptT, *pdwEffect);
        }

        // DragLeave isn't called after Drop
        if(_pdtobj != null) {
            clear_drop_tip(_pdtobj);
            SafeRelease(&_pdtobj);
        }
        _effect = DROPEFFECT_NONE;

        if(*pdwEffect == DROPEFFECT_NONE) {
            return S_OK;
        }

        HRESULT hr = DoDrop(pdtobj, grfKeyState);
        if(FAILED(hr)) {
            *pdwEffect = DROPEFFECT_NONE;
            (void)OnDropError(pdtobj);
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // the object has static lifetime, so refcounting doesn't free it

    IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv)
    {
        static QITAB const qit[] = {
            QITABENT(CDragDropHelper, IDropTarget),
            { 0 },
        };
        return QISearch(this, qit, riid, ppv);
    }

    IFACEMETHODIMP_(ULONG) AddRef()
    {
        return InterlockedIncrement(&refcount);
    }

    IFACEMETHODIMP_(ULONG) Release()
    {
        return InterlockedDecrement(&refcount);
    }

protected:
    // client provides
    virtual HRESULT on_drop_shell_item(IShellItemArray *, DWORD)
    {
        return S_OK;
    }

    virtual HRESULT on_drop_string(wchar const *)
    {
        return S_OK;
    }

    virtual HRESULT OnDropError(IDataObject * /* pdtobj */)
    {
        return S_OK;
    }

private:
    static DWORD ChooseEffect(DWORD allowed)
    {
        if(allowed & DROPEFFECT_COPY) {
            return DROPEFFECT_COPY;
        }
        if(allowed & DROPEFFECT_LINK) {
            return DROPEFFECT_LINK;
        }
        return DROPEFFECT_NONE;
    }

    static FORMATETC TextFormat()
    {
        FORMATETC f{};
        f.cfFormat = CF_UNICODETEXT;
        f.dwAspect = DVASPECT_CONTENT;
        f.tymed = TYMED_HGLOBAL;
        f.lindex = -1;
        return f;
    }

    // shell items (files) or text (a path)
    static bool CanAccept(IDataObject *pdtobj)
    {
        if(pdtobj == NULL) {
            return false;
        }
        IShellItemArray *psia;
        if(SUCCEEDED(SHCreateShellItemArrayFromDataObject(pdtobj, IID_PPV_ARGS(&psia)))) {
            psia->Release();
            return true;
        }
        FORMATETC f = TextFormat();
        return pdtobj->QueryGetData(&f) == S_OK;
    }

    HRESULT DoDrop(IDataObject *pdtobj, DWORD grfKeyState)
    {
        IShellItemArray *psia;
        if(SUCCEEDED(SHCreateShellItemArrayFromDataObject(pdtobj, IID_PPV_ARGS(&psia)))) {
            HRESULT hr = on_drop_shell_item(psia, grfKeyState);
            psia->Release();
            return hr;
        }

        FORMATETC f = TextFormat();
        STGMEDIUM s{};
        HRESULT hr = pdtobj->GetData(&f, &s);
        if(FAILED(hr)) {
            return hr;
        }
        if(s.tymed == TYMED_HGLOBAL && s.hGlobal != NULL) {
            wchar const *text = reinterpret_cast<wchar const *>(GlobalLock(s.hGlobal));
            if(text != NULL) {
                // the text isn't necessarily null terminated; cap size to avoid huge allocations
                constexpr size_t max_drop_text_chars = 32768;
                size_t max_chars = std::min<size_t>(GlobalSize(s.hGlobal) / sizeof(wchar), max_drop_text_chars);
                hr = on_drop_string(std::wstring(text, wcsnlen(text, max_chars)).c_str());
                GlobalUnlock(s.hGlobal);
            } else {
                DWORD err = GetLastError();
                hr = err != 0 ? HRESULT_FROM_WIN32(err) : E_FAIL;
            }
        } else {
            hr = DV_E_TYMED;
        }
        ReleaseStgMedium(&s);
        return hr;
    }

    long refcount{ 0 };
    IDropTargetHelper *_pdth{ NULL };
    IDataObject *_pdtobj{ NULL };
    DROPIMAGETYPE _dropImageType{ DROPIMAGE_COPY };
    PCWSTR _pszDropTipTemplate{ NULL };
    HWND _hwndRegistered{ NULL };
    DWORD _effect{ DROPEFFECT_NONE };
};
