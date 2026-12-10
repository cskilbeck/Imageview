#pragma once

//////////////////////////////////////////////////////////////////////
// ResourceFontContext
// Loads embedded RT_FONT resources via DirectWrite's Win10 in-memory
// font file loader (IDWriteFactory5).
//////////////////////////////////////////////////////////////////////

class ResourceFontContext
{
public:
    ResourceFontContext() = default;
    ~ResourceFontContext();

    void Reset();

    HRESULT Initialize(IDWriteFactory5 *factory);

    HRESULT CreateFontCollection(UINT const *resourceIDs, UINT32 resourceCount, OUT IDWriteFontCollection **result);

private:
    ResourceFontContext(ResourceFontContext const &) = delete;
    void operator=(ResourceFontContext const &) = delete;

    ComPtr<IDWriteFactory5> dwrite_factory_;
    ComPtr<IDWriteInMemoryFontFileLoader> font_loader_;
};
