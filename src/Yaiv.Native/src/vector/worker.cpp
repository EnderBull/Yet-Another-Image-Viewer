// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>
#include <wincrypt.h>
#include <shlwapi.h>
#include <gdiplus.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Data.Pdf.h>
#include <zlib.h>

extern "C" bool draw_postscript(const unsigned char*, size_t, unsigned char*, unsigned, unsigned,
                                 double, double, double, double);

namespace {
using namespace yaiv::native::document;
using Bytes = std::string_view;
using Stream = winrt::com_ptr<IStream>;

unsigned Word(Bytes b, size_t offset) {
    unsigned n = 0;
    if (offset <= b.size() && b.size() - offset >= 4) std::memcpy(&n,b.data()+offset,4);
    return n;
}

// Use the same intrinsic coordinate system for whole pages and zoom tiles.
struct Canvas {
    Job& j;
    BYTE* pixels;
    double x{}, y{}, w{}, h{};
    bool Fit(double width, double height, unsigned count = 1) {
        if (!(width > 0 && height > 0 && width <= 1000000 && height <= 1000000) ||
            j.page >= count || !std::isfinite(j.scale)) return false;
        j.count = count;
        j.sourceWidth = std::max(1L, std::lround(width));
        j.sourceHeight = std::max(1L, std::lround(height));
        x = y = 0; w = width; h = height;
        if (j.rw > 0 && j.rh > 0) {
            x = std::clamp<double>(j.x,0,width);
            y = std::clamp<double>(j.y,0,height);
            w = std::min<double>(j.rw,width-x);
            h = std::min<double>(j.rh,height-y);
        }
        if (!(w > 0 && h > 0 && std::isfinite(x) && std::isfinite(y))) return false;
        double s = std::min({j.scale > 0 ? j.scale : 1.0, MaxEdge/w, MaxEdge/h,
                             std::sqrt(j.capacity/(w*h))});
        if (j.maxWidth) s = std::min(s,j.maxWidth/w);
        if (j.maxHeight) s = std::min(s,j.maxHeight/h);
        j.width = std::max(1L,std::lround(w*s));
        j.height = std::max(1L,std::lround(h*s));
        if (j.width * j.height > j.capacity) j.height = j.capacity/j.width;
        return j.height != 0;
    }

    bool Draw(Gdiplus::Image& image, bool vector) {
        auto width = image.GetWidth(), height = image.GetHeight();
        if (!width || !height || image.GetLastStatus() != Gdiplus::Ok) return false;
        if (!vector && (width != j.width || height != j.height)) return false;
        Gdiplus::Bitmap dst(j.width,j.height,j.width*4,PixelFormat32bppPARGB,pixels);
        if (dst.GetLastStatus() != Gdiplus::Ok) return false;
        Gdiplus::Graphics g(&dst);
        g.Clear(0);
        if (!vector) g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const Gdiplus::RectF area(0,0,float(j.width),float(j.height));
        return g.DrawImage(&image,area,float(vector ? x : 0),float(vector ? y : 0),
            float(vector ? w : width),float(vector ? h : height),Gdiplus::UnitPixel) == Gdiplus::Ok;
    }
};

// A non-compatible Illustrator document can contain a perfectly valid PDF
// with only Adobe's warning. The words are often split by kerning numbers.
bool WarningText(Bytes text) {
    std::string joined;
    for (unsigned char c : text) {
        if (c >= 'A' && c <= 'Z') c += 'a'-'A';
        if (c >= 'a' && c <= 'z') joined.push_back(char(c));
    }
    return joined.find("savedwithoutpdfcontent") != joined.npos &&
           (joined.find("illustrator") != joined.npos || joined.find("pdfcompatible") != joined.npos);
}

bool WarningPage(Bytes file) {
    size_t pos = 0, budget = 16u << 20;
    std::array<char,65536> buf;
    for (int i=0; i<4096 && budget && (pos=file.find("stream",pos))!=file.npos; ++i) {
        pos += 6;
        if (pos >= 9 && file.substr(pos-9,3) == "end") continue;
        if (pos >= file.size() || (file[pos]!='\r' && file[pos]!='\n')) continue;
        if (file[pos]=='\r') ++pos;
        if (pos<file.size() && file[pos]=='\n') ++pos;
        auto stream = file.substr(pos, std::min(budget,buf.size()));
        if (stream.size()<2) continue;
        // DEFLATE can use a smaller window than the usual 32 KiB.
        if ((static_cast<unsigned char>(stream.front()) & 0x0f) == 8 &&
            (static_cast<unsigned char>(stream.front()) * 256 + static_cast<unsigned char>(stream[1])) % 31 == 0) {
            z_stream z{};
            z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(stream.data()));
            z.avail_in = unsigned(stream.size());
            z.next_out = reinterpret_cast<Bytef*>(buf.data());
            z.avail_out = unsigned(std::min(budget,buf.size()));
            if (inflateInit(&z) != Z_OK) continue;
            const int status = inflate(&z,Z_NO_FLUSH);
            inflateEnd(&z);
            if (status!=Z_OK && status!=Z_STREAM_END) continue;
            stream = Bytes(buf.data(),z.total_out);
        } else {
            stream = stream.substr(0,stream.find("endstream"));
        }
        budget -= stream.size();
        if (WarningText(stream)) return true;
    }
    return false;
}

bool Pdf(Bytes file, Canvas& c) {
    using namespace winrt::Windows::Storage::Streams;
    using namespace winrt::Windows::Data::Pdf;
    if (file.substr(0,1024).find("%PDF-")==file.npos ||
        (c.j.kind == Kind::Ai && WarningPage(file))) return false;
    InMemoryRandomAccessStream input;
    DataWriter writer(input);
    auto data = reinterpret_cast<const BYTE*>(file.data());
    writer.WriteBytes({data,data+file.size()});
    if (writer.StoreAsync().get()!=file.size()) return false;
    writer.DetachStream();
    input.Seek(0);
    auto pdf = PdfDocument::LoadFromStreamAsync(input).get();
    if (c.j.page >= pdf.PageCount()) return false;
    auto page = pdf.GetPage(c.j.page);
    auto size = page.Size();
    if (!c.Fit(size.Width,size.Height,pdf.PageCount())) return false;
    PdfPageRenderOptions options;
    if (c.j.kind == Kind::Ai) options.BackgroundColor({0,0,0,0});
    options.SourceRect({float(c.x),float(c.y),float(c.w),float(c.h)});
    options.DestinationWidth(c.j.width);
    options.DestinationHeight(c.j.height);
    InMemoryRandomAccessStream out;
    page.RenderToStreamAsync(out,options).get();
    if (!out.Size() || out.Size() > (128u<<20)) return false;
    out.Seek(0);
    DataReader reader(out);
    std::vector<BYTE> png(static_cast<size_t>(out.Size()));
    if (reader.LoadAsync(unsigned(png.size())).get()!=png.size()) return false;
    reader.ReadBytes(png);
    Stream stream;
    stream.attach(SHCreateMemStream(png.data(),unsigned(png.size())));
    if (!stream) return false;
    Gdiplus::Bitmap image(stream.get());
    return c.Draw(image,false);
}

bool Preview(Bytes file, Canvas& c) {
    for (auto tag : {Bytes("<xmpGImg:image>"),Bytes("<xapGImg:image>")}) {
        auto pos = file.find(tag);
        if (pos==file.npos) continue;
        auto text = file.substr(pos+tag.size(),8u<<20);
        auto end = text.find('<');
        if (end==text.npos) continue;
        std::string encoded;
        for (size_t i=0; i<end; ++i) {
            if (text[i]=='&') {
                auto sep=text.substr(i,8).find(';');
                if (sep==text.npos) return false;
                i+=sep;
            } else encoded.push_back(text[i]);
        }
        DWORD len=static_cast<DWORD>(encoded.size());
        std::vector<BYTE> jpg(len);
        if (!len || !CryptStringToBinaryA(encoded.data(),len,CRYPT_STRING_BASE64,jpg.data(),&len,nullptr,nullptr)
            || len<3 || jpg[0]!=0xff || jpg[1]!=0xd8 || jpg[2]!=0xff) continue;
        Stream stream;
        stream.attach(SHCreateMemStream(jpg.data(),len));
        if (!stream) continue;
        Gdiplus::Bitmap image(stream.get());
        if (image.GetWidth()>8192 || image.GetHeight()>8192 ||
            !c.Fit(image.GetWidth(),image.GetHeight()) || !c.Draw(image,true)) continue;
        unsigned lo=255, hi=0;
        for (size_t i=0; i<c.j.width*c.j.height; ++i) {
            const auto* px = c.pixels+4*i;
            unsigned luma = (px[0]+2*px[1]+px[2])/4;
            lo=std::min(lo,luma); hi=std::max(hi,luma);
        }
        if (hi>lo+12) return true;
    }
    return false;
}

bool PostScript(Bytes file, Canvas& c) {
    if (Word(file,0)==0xc6d3d0c5) {
        const auto pos=Word(file,4), n=Word(file,8);
        if (pos<30 || pos>file.size() || n>file.size()-pos) return false;
        file=file.substr(pos,n);
    }
    if (!file.starts_with("%!PS")) return false;
    for (auto tag : {Bytes("%%HiResBoundingBox:"),Bytes("%%BoundingBox:")}) {
        size_t pos=file.find(tag);
        if (pos==file.npos) continue;
        auto line=file.substr(pos+tag.size(),160);
        if (line.substr(0,16).find("(atend)")!=line.npos) line=file.substr(file.rfind(tag)+tag.size(),160);
        double l,b,r,t;
        if (sscanf_s(std::string(line).c_str(),"%lf %lf %lf %lf",&l,&b,&r,&t)!=4 ||
            !c.Fit((r-l)*4/3,(t-b)*4/3)) continue;
        return draw_postscript(reinterpret_cast<const BYTE*>(file.data()),file.size(),c.pixels,
            c.j.width,c.j.height,l+c.x*0.75,t-(c.y+c.h)*0.75,c.j.width/(c.w*0.75),c.j.height/(c.h*0.75));
    }
    return false;
}

// Validate record boundaries and exclude driver escapes before GDI+ playback.
bool Metafile(Bytes file, Canvas& c) {
    bool emf=c.j.kind==Kind::Emf;
    size_t pos=0;
    if (emf) {
        if (Word(file,0)!=EMR_HEADER || Word(file,40)!=0x464d4520) return false;
    } else {
        if (Word(file,0)==0x9ac6cdd7) pos=22;
        if ((Word(file,pos)>>16)!=9) return false;
        pos+=18;
    }
    bool eof=false;
    while (pos < file.size()) {
        size_t n=emf ? Word(file,pos+4) : size_t(Word(file,pos))*2;
        if (n<(emf?8:6) || n>file.size()-pos) return false;
        const auto type=emf ? Word(file,pos) : Word(file,pos+4)&0xffff;
        if (emf ? (type==105 /* DrawEscape */ || type==106 /* ExtEscape */ || type==110 /* NamedEscape */ ||
                   type==EMR_GLSRECORD || type==EMR_GLSBOUNDEDRECORD) : type==META_ESCAPE) return false;
        if (type==(emf?EMR_EOF:0u)) {eof=true;break;}
        pos+=n;
    }
    if (!eof) return false;
    Stream stream;
    stream.attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(file.data()),unsigned(file.size())));
    if (!stream) return false;
    Gdiplus::Metafile image(stream.get());
    return image.GetLastStatus()==Gdiplus::Ok && c.Fit(image.GetWidth(),image.GetHeight()) && c.Draw(image,true);
}

bool Render(Job& j, BYTE* memory) {
    Canvas canvas{j,memory+j.Offset()};
    Bytes file(reinterpret_cast<char*>(memory+sizeof(Job)),j.length);
    if (j.kind==Kind::Preview) return Preview(file,canvas);
    if (j.kind==Kind::Emf || j.kind==Kind::Wmf) return Metafile(file,canvas);
    if (j.kind==Kind::Ai || j.kind==Kind::Pdf) {
        try { if (Pdf(file,canvas)) return true; } catch (...) {}
    }
    return (j.kind==Kind::Ai || j.kind==Kind::Eps) && PostScript(file,canvas);
}
} // namespace

int wmain(int argc,wchar_t** argv) {
    using namespace yaiv::native::document;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc!=3 || !std::wstring_view(argv[1]).starts_with(Prefix)) return 1;
    const auto size=wcstoul(argv[2],nullptr,10);
    if (size<sizeof(Job) || size>sizeof(Job)+MaxInput+MaxPixels*4) return 1;
    auto handle=OpenFileMappingW(FILE_MAP_WRITE,FALSE,argv[1]);
    if (!handle) return 1;
    auto* memory=static_cast<BYTE*>(MapViewOfFile(handle,FILE_MAP_WRITE,0,0,size));
    CloseHandle(handle);
    if (!memory) return 1;
    Job j;
    std::memcpy(&j,memory,sizeof(j));
    if (!j.length || j.length>MaxInput || !j.capacity || j.capacity>MaxPixels || j.Size()!=size) return 1;
    Gdiplus::GdiplusStartupInput options;
    ULONG_PTR token;
    if (Gdiplus::GdiplusStartup(&token,&options,nullptr)!=Gdiplus::Ok) return 1;
    bool ok=false;
    try {
        winrt::init_apartment();
        ok=Render(j,memory);
    } catch (...) {}
    if (ok) std::memcpy(memory,&j,sizeof(j));
    UnmapViewOfFile(memory);
    Gdiplus::GdiplusShutdown(token);
    return ok ? 0 : 1;
}
