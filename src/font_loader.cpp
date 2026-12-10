#include "pch.h"

//////////////////////////////////////////////////////////////////////
// ResourceFontContext
//////////////////////////////////////////////////////////////////////

ResourceFontContext::~ResourceFontContext()
{
    Reset();
}

void ResourceFontContext::Reset()
{
    if(dwrite_factory_ && font_loader_) {
        dwrite_factory_->UnregisterFontFileLoader(font_loader_.Get());
    }
    font_loader_.Reset();
    dwrite_factory_.Reset();
}

HRESULT ResourceFontContext::Initialize(IDWriteFactory5 *factory)
{
    Reset();

    if(factory == null) {
        return E_INVALIDARG;
    }

    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    CHK_HR(factory->CreateInMemoryFontFileLoader(&loader));
    CHK_HR(factory->RegisterFontFileLoader(loader.Get()));

    dwrite_factory_ = factory;
    font_loader_ = std::move(loader);
    return S_OK;
}

HRESULT ResourceFontContext::CreateFontCollection(UINT const *resourceIDs,
                                                  UINT32 resourceCount,
                                                  OUT IDWriteFontCollection **result)
{
    if(result == null) {
        return E_POINTER;
    }
    *result = null;

    if(!dwrite_factory_ || !font_loader_) {
        return E_UNEXPECTED;
    }

    static int const module_anchor = 0;
    HMODULE module = null;
    CHK_BOOL(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&module_anchor),
                                &module));

    ComPtr<IDWriteFontSetBuilder1> builder;
    CHK_HR(dwrite_factory_->CreateFontSetBuilder(&builder));

    for(UINT32 i = 0; i < resourceCount; ++i) {
        HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(resourceIDs[i]), RT_FONT);
        CHK_BOOL(resource != null);
        HGLOBAL mem = LoadResource(module, resource);
        CHK_BOOL(mem != null);
        void const *ptr = LockResource(mem);
        CHK_BOOL(ptr != null);
        DWORD size = SizeofResource(module, resource);
        CHK_BOOL(size != 0);

        ComPtr<IDWriteFontFile> font_file;
        // RT_FONT data lives in the loaded image for the process lifetime, so no owner IUnknown is required
        CHK_HR(font_loader_->CreateInMemoryFontFileReference(dwrite_factory_.Get(), ptr, size, null, &font_file));
        CHK_HR(builder->AddFontFile(font_file.Get()));
    }

    ComPtr<IDWriteFontSet> font_set;
    CHK_HR(builder->CreateFontSet(&font_set));

    ComPtr<IDWriteFontCollection1> collection;
    CHK_HR(dwrite_factory_->CreateFontCollectionFromFontSet(font_set.Get(), &collection));

    *result = collection.Detach();
    return S_OK;
}
