// ImgSpec - print still image file information as JSON.
//
// Reads width / height / format / color type / bit depth / channels /
// compression / dpi and more from png, jpeg, tiff, tga, sgi and many
// other still image formats. Sister tool of MovSpec (movie files).
//
// Engine:
//   1. Built-in parsers handle the formats listed in the README directly,
//      with no external tool.
//   2. If a file is not recognised and ffprobe (FFmpeg) is found, it is
//      used as a fallback.
//
// Single file, C++17 (also builds as C++20), no external libraries.
// Build (Windows, MSVC):  cl /EHsc /std:c++17 /O2 /utf-8 imgspec.cpp
// Build (g++):            g++ -std=c++17 -O2 -o imgspec imgspec.cpp

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

static const char* kVersion = "1.0.0";

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// Path from a UTF-8 string (u8path is deprecated in C++20, hence iterators).
static fs::path pathFromUtf8(const std::string& s) {
#ifdef _WIN32
#if defined(__cpp_lib_char8_t) && __cpp_lib_char8_t >= 201907L
    return fs::path(std::u8string(s.begin(), s.end()));
#else
    return fs::u8path(s);
#endif
#else
    return fs::path(s);
#endif
}

static std::string pathToUtf8(const fs::path& p) {
#ifdef _WIN32
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
#else
    return p.string();
#endif
}

static std::string extensionOf(const std::string& path) {
    std::string name = pathToUtf8(pathFromUtf8(path).filename());
    size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return "";
    return toLower(name.substr(dot + 1));
}

static std::optional<double> parseDouble(const std::string& s) {
    if (s.empty() || s == "N/A") return std::nullopt;
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) return std::nullopt;
    return v;
}

static std::optional<long long> parseInt(const std::string& s) {
    if (s.empty() || s == "N/A") return std::nullopt;
    char* end = nullptr;
    long long v = std::strtoll(s.c_str(), &end, 10);
    if (end == s.c_str()) return std::nullopt;
    return v;
}

static std::string formatNumber(double v, int decimals = 3) {
    if (!std::isfinite(v)) return "null";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    std::string s = buf;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

static double roundDpi(double v) { return std::round(v * 100.0) / 100.0; }

static std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Data model
// ---------------------------------------------------------------------------

struct Detail {
    std::string key;
    enum class Type { Str, Int, Double, Bool } type = Type::Str;
    std::string str;
    long long num = 0;
    double dbl = 0;
    bool boolean = false;
};

struct ImageInfo {
    std::string file;
    std::string fileName;
    std::string format;       // png / jpeg / tiff / tga / sgi / ...
    std::string formatName;   // long name, when known
    std::string source;       // "builtin" or "ffprobe"
    std::optional<long long> sizeBytes;
    std::optional<long long> width, height;
    std::optional<long long> bitDepth;       // bits per channel
    std::optional<long long> bitsPerPixel;
    std::optional<long long> channels;
    std::string colorType;                   // RGB / RGBA / Grayscale / Palette / CMYK ...
    std::optional<bool> hasAlpha;
    std::string compression;                 // deflate / jpeg / lzw / rle / none ...
    std::optional<double> dpiX, dpiY;
    std::optional<long long> orientation;    // EXIF orientation 1-8
    std::optional<long long> frames;         // animation frames / pages, when > 1 known
    std::vector<Detail> details;
    std::string error;

    bool ok() const { return error.empty(); }

    void detail(const std::string& key, const std::string& v) {
        if (v.empty()) return;
        Detail d; d.key = key; d.type = Detail::Type::Str; d.str = v;
        details.push_back(d);
    }
    void detail(const std::string& key, long long v) {
        Detail d; d.key = key; d.type = Detail::Type::Int; d.num = v;
        details.push_back(d);
    }
    void detail(const std::string& key, double v) {
        Detail d; d.key = key; d.type = Detail::Type::Double; d.dbl = v;
        details.push_back(d);
    }
    void detail(const std::string& key, bool v) {
        Detail d; d.key = key; d.type = Detail::Type::Bool; d.boolean = v;
        details.push_back(d);
    }
};

// ---------------------------------------------------------------------------
// JSON output
// ---------------------------------------------------------------------------

struct JsonWriter {
    bool pretty = true;
    std::string out;
    int indent = 0;

    void nl() {
        if (pretty) {
            out += "\n";
            out.append(static_cast<size_t>(indent) * 2, ' ');
        }
    }
    void raw(const std::string& s) { out += s; }
    void key(const std::string& k, bool first) {
        if (!first) out += ",";
        nl();
        out += "\"" + jsonEscape(k) + "\":";
        if (pretty) out += " ";
    }
    void str(const std::string& v) { out += "\"" + jsonEscape(v) + "\""; }
    void num(long long v) { out += std::to_string(v); }
    void num(double v) { out += formatNumber(v); }
    void boolean(bool v) { out += v ? "true" : "false"; }
    void null() { out += "null"; }
    void optNum(const std::optional<long long>& v) { v ? num(*v) : null(); }
    void optNum(const std::optional<double>& v) { v ? num(*v) : null(); }
    void optBool(const std::optional<bool>& v) { v ? boolean(*v) : null(); }
    void optStr(const std::string& v) { v.empty() ? null() : str(v); }
};

static void writeImage(JsonWriter& w, const ImageInfo& m) {
    w.raw("{");
    w.indent++;
    bool first = true;
    auto field = [&](const std::string& k) { w.key(k, first); first = false; };

    field("file"); w.str(m.file);
    if (!m.ok()) {
        field("error"); w.str(m.error);
        w.indent--;
        w.nl();
        w.raw("}");
        return;
    }

    field("fileName"); w.str(m.fileName);
    field("format"); w.optStr(m.format);
    if (!m.formatName.empty()) { field("formatName"); w.str(m.formatName); }
    field("sizeBytes"); w.optNum(m.sizeBytes);
    field("width"); w.optNum(m.width);
    field("height"); w.optNum(m.height);
    if (m.orientation && *m.orientation >= 5 && *m.orientation <= 8 &&
        m.width && m.height) {
        field("displayWidth"); w.num(*m.height);
        field("displayHeight"); w.num(*m.width);
    }
    field("bitDepth"); w.optNum(m.bitDepth);
    field("bitsPerPixel"); w.optNum(m.bitsPerPixel);
    field("channels"); w.optNum(m.channels);
    field("colorType"); w.optStr(m.colorType);
    field("hasAlpha"); w.optBool(m.hasAlpha);
    field("compression"); w.optStr(m.compression);
    field("dpiX"); w.optNum(m.dpiX);
    field("dpiY"); w.optNum(m.dpiY);
    field("orientation"); w.optNum(m.orientation);
    field("frames"); w.optNum(m.frames);
    field("source"); w.str(m.source);

    if (!m.details.empty()) {
        field("details");
        w.raw("{");
        w.indent++;
        bool dfirst = true;
        for (const auto& d : m.details) {
            w.key(d.key, dfirst);
            dfirst = false;
            switch (d.type) {
                case Detail::Type::Str: w.str(d.str); break;
                case Detail::Type::Int: w.num(d.num); break;
                case Detail::Type::Double: w.num(d.dbl); break;
                case Detail::Type::Bool: w.boolean(d.boolean); break;
            }
        }
        w.indent--;
        w.nl();
        w.raw("}");
    }

    w.indent--;
    w.nl();
    w.raw("}");
}

static std::string toJson(const std::vector<ImageInfo>& images, bool pretty) {
    JsonWriter w;
    w.pretty = pretty;
    w.raw("[");
    w.indent++;
    for (size_t i = 0; i < images.size(); ++i) {
        if (i) w.raw(",");
        w.nl();
        writeImage(w, images[i]);
    }
    w.indent--;
    if (!images.empty()) w.nl();
    w.raw("]");
    if (pretty) w.raw("\n");
    return w.out;
}

// ---------------------------------------------------------------------------
// File reader + byte helpers
// ---------------------------------------------------------------------------

struct Reader {
    std::ifstream in;
    uint64_t fileSize = 0;

    bool open(const std::string& path) {
        in.open(pathFromUtf8(path), std::ios::binary);
        if (!in) return false;
        in.seekg(0, std::ios::end);
        fileSize = static_cast<uint64_t>(in.tellg());
        in.seekg(0, std::ios::beg);
        return true;
    }
    bool readAt(uint64_t pos, void* dst, size_t len) {
        if (pos + len > fileSize) return false;
        in.clear();
        in.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
        in.read(static_cast<char*>(dst), static_cast<std::streamsize>(len));
        return static_cast<size_t>(in.gcount()) == len;
    }
    bool readBytes(uint64_t pos, size_t len, std::vector<uint8_t>& out) {
        out.assign(len, 0);
        return len == 0 || readAt(pos, out.data(), len);
    }
    std::string readStringAt(uint64_t pos, size_t len) {
        std::vector<uint8_t> b;
        if (!readBytes(pos, len, b)) return "";
        return std::string(reinterpret_cast<const char*>(b.data()), b.size());
    }
};

static uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
static uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4);
}
static uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t* p) {
    return p[0] | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
static std::string fourcc(const uint8_t* p) {
    return std::string(reinterpret_cast<const char*>(p), 4);
}
static std::string cleanText(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == 0) break;
        if (c >= 0x20 || c == '\t') out += static_cast<char>(c);
    }
    return trim(out);
}

// EXIF orientation from a TIFF-structured blob (JPEG APP1 / PNG eXIf /
// WebP EXIF). Returns 0 when not found.
static int exifOrientation(const uint8_t* data, size_t len) {
    if (len < 8) return 0;
    bool le;
    if (data[0] == 'I' && data[1] == 'I') le = true;
    else if (data[0] == 'M' && data[1] == 'M') le = false;
    else return 0;
    auto u16 = [&](size_t off) -> uint32_t {
        if (off + 2 > len) return 0;
        return le ? le16(data + off) : be16(data + off);
    };
    auto u32 = [&](size_t off) -> uint32_t {
        if (off + 4 > len) return 0;
        return le ? le32(data + off) : be32(data + off);
    };
    if (u16(2) != 42) return 0;
    uint32_t ifd = u32(4);
    if (ifd + 2 > len) return 0;
    uint32_t count = u16(ifd);
    for (uint32_t i = 0; i < count; ++i) {
        size_t entry = ifd + 2 + static_cast<size_t>(i) * 12;
        if (entry + 12 > len) break;
        if (u16(entry) == 0x0112) {  // Orientation
            uint32_t v = u16(entry + 8);
            if (v >= 1 && v <= 8) return static_cast<int>(v);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Built-in parsers
// ---------------------------------------------------------------------------

static bool parsePng(Reader& r, ImageInfo& m) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t head[8];
    if (!r.readAt(0, head, 8) || std::memcmp(head, sig, 8) != 0) return false;

    m.format = "png";
    m.formatName = "Portable Network Graphics";
    m.compression = "deflate";
    bool hasTrns = false, seenIhdr = false;
    int textChunks = 0;
    uint64_t pos = 8;
    for (int iter = 0; iter < 100000 && pos + 8 <= r.fileSize; ++iter) {
        uint8_t hdr[8];
        if (!r.readAt(pos, hdr, 8)) break;
        uint32_t len = be32(hdr);
        std::string type = fourcc(hdr + 4);
        uint64_t body = pos + 8;
        if (body + len > r.fileSize) break;

        std::vector<uint8_t> b;
        auto load = [&](size_t maxLen) {
            return r.readBytes(body, std::min<size_t>(len, maxLen), b);
        };

        if (type == "IHDR" && load(13) && b.size() >= 13) {
            seenIhdr = true;
            m.width = be32(&b[0]);
            m.height = be32(&b[4]);
            m.bitDepth = b[8];
            int ct = b[9];
            m.detail("colorTypeCode", static_cast<long long>(ct));
            switch (ct) {
                case 0: m.colorType = "Grayscale"; m.channels = 1; break;
                case 2: m.colorType = "RGB"; m.channels = 3; break;
                case 3: m.colorType = "Palette"; m.channels = 1; break;
                case 4: m.colorType = "Grayscale+Alpha"; m.channels = 2; break;
                case 6: m.colorType = "RGBA"; m.channels = 4; break;
                default: m.colorType = "Unknown"; break;
            }
            m.hasAlpha = (ct == 4 || ct == 6);
            m.detail("interlaced", b[12] != 0);
        } else if (type == "PLTE") {
            m.detail("paletteEntries", static_cast<long long>(len / 3));
        } else if (type == "tRNS") {
            hasTrns = true;
        } else if (type == "pHYs" && load(9) && b.size() >= 9) {
            uint32_t ppuX = be32(&b[0]), ppuY = be32(&b[4]);
            if (b[8] == 1 && ppuX > 0) {  // pixels per metre
                m.dpiX = roundDpi(ppuX * 0.0254);
                m.dpiY = roundDpi(ppuY * 0.0254);
            }
        } else if (type == "gAMA" && load(4) && b.size() >= 4) {
            m.detail("gamma", be32(&b[0]) / 100000.0);
        } else if (type == "iCCP" && load(80)) {
            m.detail("iccProfile", cleanText(std::string(
                reinterpret_cast<const char*>(b.data()), b.size())));
        } else if (type == "sRGB" && load(1) && !b.empty()) {
            static const char* intents[] = {"perceptual", "relative colorimetric",
                                            "saturation", "absolute colorimetric"};
            if (b[0] < 4) m.detail("srgbRenderingIntent", std::string(intents[b[0]]));
        } else if (type == "acTL" && load(8) && b.size() >= 8) {
            m.format = "apng";
            m.formatName = "Animated Portable Network Graphics";
            m.frames = be32(&b[0]);
            m.detail("animated", true);
            m.detail("loopCount", static_cast<long long>(be32(&b[4])));
        } else if (type == "eXIf" && load(65536)) {
            int ori = exifOrientation(b.data(), b.size());
            if (ori) m.orientation = ori;
        } else if (type == "tEXt" && load(256)) {
            ++textChunks;
            std::string text(reinterpret_cast<const char*>(b.data()), b.size());
            size_t nul = text.find('\0');
            if (nul != std::string::npos && text.substr(0, nul) == "Software")
                m.detail("software", cleanText(text.substr(nul + 1)));
        } else if (type == "iTXt" || type == "zTXt") {
            ++textChunks;
        } else if (type == "IEND") {
            break;
        }
        pos = body + len + 4;  // body + CRC
    }
    if (!seenIhdr) return false;
    if (hasTrns) {
        m.hasAlpha = true;
        m.detail("transparencyChunk", true);
    }
    if (textChunks) m.detail("textChunks", static_cast<long long>(textChunks));
    if (m.bitDepth && m.channels)
        m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.source = "builtin";
    return true;
}

static bool parseJpeg(Reader& r, ImageInfo& m) {
    uint8_t head[2];
    if (!r.readAt(0, head, 2) || head[0] != 0xFF || head[1] != 0xD8) return false;

    m.format = "jpeg";
    m.formatName = "JPEG";
    m.compression = "jpeg";
    bool seenSof = false;
    int adobeTransform = -1;
    uint64_t pos = 2;
    for (int iter = 0; iter < 10000 && pos + 4 <= r.fileSize; ++iter) {
        uint8_t marker[2];
        if (!r.readAt(pos, marker, 2)) break;
        if (marker[0] != 0xFF) break;
        uint8_t code = marker[1];
        if (code == 0xD9 || code == 0xDA) break;       // EOI / SOS: image data follows
        if (code == 0x01 || (code >= 0xD0 && code <= 0xD7)) { pos += 2; continue; }
        uint8_t lenBuf[2];
        if (!r.readAt(pos + 2, lenBuf, 2)) break;
        uint32_t segLen = be16(lenBuf);
        if (segLen < 2 || pos + 2 + segLen > r.fileSize) break;
        uint64_t body = pos + 4;
        uint32_t bodyLen = segLen - 2;

        std::vector<uint8_t> b;
        auto load = [&](size_t maxLen) {
            return r.readBytes(body, std::min<size_t>(bodyLen, maxLen), b);
        };

        bool isSof = (code >= 0xC0 && code <= 0xCF &&
                      code != 0xC4 && code != 0xC8 && code != 0xCC);
        if (isSof && load(64) && b.size() >= 6) {
            seenSof = true;
            m.bitDepth = b[0];
            m.height = be16(&b[1]);
            m.width = be16(&b[3]);
            m.channels = b[5];
            bool progressive = (code == 0xC2 || code == 0xC6 ||
                                code == 0xCA || code == 0xCE);
            m.detail("progressive", progressive);
            m.detail("sofMarker", static_cast<long long>(code));
            // Component sampling factors, e.g. "2x2,1x1,1x1".
            std::string sampling;
            for (int i = 0; i < b[5] && 6 + i * 3 + 2 < static_cast<int>(b.size()); ++i) {
                uint8_t hv = b[6 + i * 3 + 1];
                if (i) sampling += ",";
                sampling += std::to_string(hv >> 4) + "x" + std::to_string(hv & 0x0F);
            }
            m.detail("samplingFactors", sampling);
        } else if (code == 0xE0 && load(16) && b.size() >= 12 &&
                   std::memcmp(b.data(), "JFIF\0", 5) == 0) {
            int unit = b[7];
            uint32_t dx = be16(&b[8]), dy = be16(&b[10]);
            if (unit == 1 && dx > 0) { m.dpiX = dx; m.dpiY = dy; }
            else if (unit == 2 && dx > 0) { m.dpiX = roundDpi(dx * 2.54); m.dpiY = roundDpi(dy * 2.54); }
            m.detail("jfifVersion", std::to_string(b[5]) + "." + std::to_string(b[6]));
        } else if (code == 0xE1 && load(65536) && b.size() > 6 &&
                   std::memcmp(b.data(), "Exif\0\0", 6) == 0) {
            int ori = exifOrientation(b.data() + 6, b.size() - 6);
            if (ori) m.orientation = ori;
            m.detail("hasExif", true);
        } else if (code == 0xE2 && load(14) && b.size() >= 14 &&
                   std::memcmp(b.data(), "ICC_PROFILE\0", 12) == 0) {
            m.detail("hasIccProfile", true);
        } else if (code == 0xEE && load(12) && b.size() >= 12 &&
                   std::memcmp(b.data(), "Adobe", 5) == 0) {
            adobeTransform = b[11];
        } else if (code == 0xDD && load(2) && b.size() >= 2) {
            m.detail("restartInterval", static_cast<long long>(be16(&b[0])));
        } else if (code == 0xFE && load(256)) {
            m.detail("comment", cleanText(std::string(
                reinterpret_cast<const char*>(b.data()), b.size())));
        }
        pos += 2 + segLen;
    }
    if (!seenSof) return false;
    if (m.channels) {
        switch (*m.channels) {
            case 1: m.colorType = "Grayscale"; break;
            case 3: m.colorType = "RGB"; break;
            case 4: m.colorType = (adobeTransform == 2) ? "YCCK" : "CMYK"; break;
            default: m.colorType = "Unknown"; break;
        }
        if (m.bitDepth) m.bitsPerPixel = *m.bitDepth * *m.channels;
    }
    m.hasAlpha = false;
    m.source = "builtin";
    return true;
}

// JPEG 2000 codestream (FF4F) and JP2 container.
static bool parseJpeg2000(Reader& r, ImageInfo& m) {
    uint8_t head[12];
    if (!r.readAt(0, head, 12)) return false;
    bool jp2 = std::memcmp(head, "\x00\x00\x00\x0CjP  \r\n\x87\n", 12) == 0;
    bool codestream = (head[0] == 0xFF && head[1] == 0x4F);
    if (!jp2 && !codestream) return false;

    m.format = jp2 ? "jp2" : "j2k";
    m.formatName = "JPEG 2000";
    m.compression = "jpeg2000";

    if (codestream) {
        // SOC then SIZ marker segment.
        uint8_t buf[40];
        if (!r.readAt(2, buf, 40) || buf[0] != 0xFF || buf[1] != 0x51) return false;
        uint32_t xsiz = be32(&buf[6]), ysiz = be32(&buf[10]);
        uint32_t xosiz = be32(&buf[14]), yosiz = be32(&buf[18]);
        m.width = static_cast<long long>(xsiz - xosiz);
        m.height = static_cast<long long>(ysiz - yosiz);
        m.channels = be16(&buf[38]);
        // First component depth is after the fixed part; read it if present.
        uint8_t ssiz = 0;
        if (r.readAt(2 + 40, &ssiz, 1)) m.bitDepth = (ssiz & 0x7F) + 1;
    } else {
        // Scan JP2 boxes for ihdr inside jp2h.
        uint64_t pos = 0;
        bool found = false;
        for (int iter = 0; iter < 1000 && pos + 8 <= r.fileSize && !found; ++iter) {
            uint8_t hdr[8];
            if (!r.readAt(pos, hdr, 8)) break;
            uint64_t size = be32(hdr);
            std::string type = fourcc(hdr + 4);
            if (size == 1) {
                uint8_t ext[8];
                if (!r.readAt(pos + 8, ext, 8)) break;
                size = be64(ext);
            } else if (size == 0) {
                size = r.fileSize - pos;
            }
            if (size < 8) break;
            if (type == "jp2h") {
                uint64_t inner = pos + 8, innerEnd = pos + size;
                while (inner + 8 <= innerEnd) {
                    uint8_t ih[8];
                    if (!r.readAt(inner, ih, 8)) break;
                    uint64_t isize = be32(ih);
                    if (isize < 8) break;
                    if (fourcc(ih + 4) == "ihdr" && isize >= 22) {
                        std::vector<uint8_t> b;
                        if (r.readBytes(inner + 8, 14, b) && b.size() >= 14) {
                            m.height = be32(&b[0]);
                            m.width = be32(&b[4]);
                            m.channels = be16(&b[8]);
                            m.bitDepth = (b[10] & 0x7F) + 1;
                            found = true;
                        }
                    }
                    inner += isize;
                }
            }
            pos += size;
        }
        if (!found) return false;
    }
    if (m.channels) {
        m.colorType = (*m.channels == 1) ? "Grayscale"
                    : (*m.channels == 3) ? "RGB"
                    : (*m.channels == 4) ? "RGBA" : "Unknown";
        m.hasAlpha = (*m.channels == 4 || *m.channels == 2);
        if (m.bitDepth) m.bitsPerPixel = *m.bitDepth * *m.channels;
    }
    m.source = "builtin";
    return true;
}

struct TiffTag {
    uint16_t type = 0;
    uint64_t count = 0;
    uint64_t valueOffset = 0;  // file offset of the value(s)
};

static bool parseTiff(Reader& r, ImageInfo& m) {
    uint8_t head[8];
    if (!r.readAt(0, head, 8)) return false;
    bool le;
    if (head[0] == 'I' && head[1] == 'I') le = true;
    else if (head[0] == 'M' && head[1] == 'M') le = false;
    else return false;
    auto u16 = [&](const uint8_t* p) { return le ? le16(p) : be16(p); };
    auto u32 = [&](const uint8_t* p) { return le ? le32(p) : be32(p); };
    uint16_t magic = u16(head + 2);
    bool big = (magic == 43);
    if (magic != 42 && !big) return false;

    uint64_t firstIfd;
    if (big) {
        uint8_t buf[16];
        if (!r.readAt(0, buf, 16)) return false;
        // offset size (2 bytes, =8), reserved (2), first IFD offset (8)
        firstIfd = le ? (static_cast<uint64_t>(le32(buf + 8)) |
                         (static_cast<uint64_t>(le32(buf + 12)) << 32))
                      : be64(buf + 8);
    } else {
        firstIfd = u32(head + 4);
    }

    auto typeSize = [](uint16_t t) -> uint64_t {
        switch (t) {
            case 1: case 2: case 6: case 7: return 1;
            case 3: case 8: return 2;
            case 4: case 9: case 11: return 4;
            case 5: case 10: case 12: case 16: case 17: case 18: return 8;
            default: return 1;
        }
    };

    std::map<uint16_t, TiffTag> tags;
    long long pages = 0;
    uint64_t ifd = firstIfd;
    std::set<uint64_t> visited;
    while (ifd != 0 && ifd < r.fileSize && !visited.count(ifd) && pages < 10000) {
        visited.insert(ifd);
        ++pages;
        uint64_t count;
        uint64_t entriesPos;
        if (big) {
            uint8_t buf[8];
            if (!r.readAt(ifd, buf, 8)) break;
            count = le ? (static_cast<uint64_t>(le32(buf)) |
                          (static_cast<uint64_t>(le32(buf + 4)) << 32))
                       : be64(buf);
            entriesPos = ifd + 8;
        } else {
            uint8_t buf[2];
            if (!r.readAt(ifd, buf, 2)) break;
            count = u16(buf);
            entriesPos = ifd + 2;
        }
        uint64_t entrySize = big ? 20 : 12;
        if (pages == 1) {
            for (uint64_t i = 0; i < count && i < 100000; ++i) {
                std::vector<uint8_t> e;
                if (!r.readBytes(entriesPos + i * entrySize,
                                 static_cast<size_t>(entrySize), e)) break;
                TiffTag t;
                t.type = u16(&e[2]);
                if (big) {
                    t.count = le ? (static_cast<uint64_t>(le32(&e[4])) |
                                    (static_cast<uint64_t>(le32(&e[8])) << 32))
                                 : be64(&e[4]);
                    uint64_t total = t.count * typeSize(t.type);
                    t.valueOffset = (total <= 8)
                        ? entriesPos + i * entrySize + 12
                        : (le ? (static_cast<uint64_t>(le32(&e[12])) |
                                 (static_cast<uint64_t>(le32(&e[16])) << 32))
                              : be64(&e[12]));
                } else {
                    t.count = u32(&e[4]);
                    uint64_t total = t.count * typeSize(t.type);
                    t.valueOffset = (total <= 4)
                        ? entriesPos + i * entrySize + 8
                        : u32(&e[8]);
                }
                tags[u16(&e[0])] = t;
            }
        }
        uint64_t nextPos = entriesPos + count * entrySize;
        if (big) {
            uint8_t buf[8];
            if (!r.readAt(nextPos, buf, 8)) break;
            ifd = le ? (static_cast<uint64_t>(le32(buf)) |
                        (static_cast<uint64_t>(le32(buf + 4)) << 32))
                     : be64(buf);
        } else {
            uint8_t buf[4];
            if (!r.readAt(nextPos, buf, 4)) break;
            ifd = u32(buf);
        }
    }
    if (pages == 0 || tags.empty()) return false;

    auto tagInt = [&](uint16_t id) -> std::optional<long long> {
        auto it = tags.find(id);
        if (it == tags.end() || it->second.count == 0) return std::nullopt;
        std::vector<uint8_t> b;
        if (!r.readBytes(it->second.valueOffset,
                         static_cast<size_t>(std::min<uint64_t>(
                             typeSize(it->second.type), 8)), b) || b.empty())
            return std::nullopt;
        switch (it->second.type) {
            case 1: case 6: case 7: return b[0];
            case 3: case 8: return b.size() >= 2 ? u16(&b[0]) : b[0];
            case 4: case 9: return b.size() >= 4 ? u32(&b[0]) : 0;
            case 16: case 17: case 18:
                return b.size() >= 8
                    ? static_cast<long long>(le
                        ? (static_cast<uint64_t>(le32(&b[0])) |
                           (static_cast<uint64_t>(le32(&b[4])) << 32))
                        : be64(&b[0]))
                    : 0;
            default: return std::nullopt;
        }
    };
    auto tagRational = [&](uint16_t id) -> std::optional<double> {
        auto it = tags.find(id);
        if (it == tags.end()) return std::nullopt;
        std::vector<uint8_t> b;
        if (!r.readBytes(it->second.valueOffset, 8, b) || b.size() < 8)
            return std::nullopt;
        uint32_t num = u32(&b[0]), den = u32(&b[4]);
        if (den == 0) return std::nullopt;
        return static_cast<double>(num) / den;
    };
    auto tagString = [&](uint16_t id) -> std::string {
        auto it = tags.find(id);
        if (it == tags.end() || it->second.type != 2) return "";
        size_t len = static_cast<size_t>(std::min<uint64_t>(it->second.count, 256));
        return cleanText(r.readStringAt(it->second.valueOffset, len));
    };

    std::string ext = extensionOf(m.file);
    if (ext == "dng") { m.format = "dng"; m.formatName = "Digital Negative"; }
    else if (ext == "cr2") { m.format = "cr2"; m.formatName = "Canon RAW"; }
    else if (ext == "nef") { m.format = "nef"; m.formatName = "Nikon RAW"; }
    else { m.format = "tiff"; m.formatName = big ? "BigTIFF" : "TIFF"; }

    m.width = tagInt(256);
    m.height = tagInt(257);
    m.bitDepth = tagInt(258);
    m.channels = tagInt(277);
    m.orientation = tagInt(274);
    if (pages > 1) m.frames = pages;
    m.detail("pages", pages);
    m.detail("byteOrder", std::string(le ? "little-endian" : "big-endian"));
    if (big) m.detail("bigTiff", true);

    if (auto comp = tagInt(259)) {
        static const std::map<long long, std::string> names = {
            {1, "none"}, {2, "ccitt-rle"}, {3, "ccitt-g3"}, {4, "ccitt-g4"},
            {5, "lzw"}, {6, "jpeg-old"}, {7, "jpeg"}, {8, "deflate"},
            {32773, "packbits"}, {32809, "thunderscan"}, {32946, "deflate"},
            {34712, "jpeg2000"}, {34887, "lerc"}, {50000, "zstd"},
        };
        auto it = names.find(*comp);
        m.compression = (it != names.end()) ? it->second
                                            : "code-" + std::to_string(*comp);
    }
    long long photometric = tagInt(262).value_or(-1);
    long long extraSamples = 0;
    if (auto it = tags.find(338); it != tags.end())
        extraSamples = static_cast<long long>(it->second.count);
    switch (photometric) {
        case 0: case 1: m.colorType = "Grayscale"; break;
        case 2: m.colorType = "RGB"; break;
        case 3: m.colorType = "Palette"; break;
        case 4: m.colorType = "Mask"; break;
        case 5: m.colorType = "CMYK"; break;
        case 6: m.colorType = "YCbCr"; break;
        case 8: m.colorType = "Lab"; break;
        case 32803: m.colorType = "Color Filter Array"; break;
        default: break;
    }
    m.hasAlpha = extraSamples > 0;
    if (m.hasAlpha.value_or(false) && m.colorType == "RGB") m.colorType = "RGBA";
    if (m.bitDepth && m.channels) m.bitsPerPixel = *m.bitDepth * *m.channels;

    long long resUnit = tagInt(296).value_or(2);
    if (auto rx = tagRational(282)) {
        if (resUnit == 2) m.dpiX = roundDpi(*rx);
        else if (resUnit == 3) m.dpiX = roundDpi(*rx * 2.54);
    }
    if (auto ry = tagRational(283)) {
        if (resUnit == 2) m.dpiY = roundDpi(*ry);
        else if (resUnit == 3) m.dpiY = roundDpi(*ry * 2.54);
    }
    if (tagInt(322) && tagInt(323)) {
        m.detail("tiled", true);
        m.detail("tileWidth", *tagInt(322));
        m.detail("tileLength", *tagInt(323));
    }
    if (auto planar = tagInt(284))
        m.detail("planarConfig", std::string(*planar == 2 ? "planar" : "chunky"));
    if (auto sampleFormat = tagInt(339))
        m.detail("sampleFormat", std::string(*sampleFormat == 3 ? "float"
                                           : *sampleFormat == 2 ? "signed-int"
                                                                : "unsigned-int"));
    m.detail("make", tagString(271));
    m.detail("model", tagString(272));
    m.detail("software", tagString(305));
    m.detail("dateTime", tagString(306));
    m.detail("artist", tagString(315));
    m.source = "builtin";
    return m.width.has_value() && m.height.has_value();
}

static bool parseTga(Reader& r, ImageInfo& m) {
    std::string ext = extensionOf(m.file);
    bool extMatch = (ext == "tga" || ext == "icb" || ext == "vda" || ext == "vst");
    // Footer signature identifies TGA regardless of extension.
    bool footer = false;
    if (r.fileSize >= 26) {
        std::string tail = r.readStringAt(r.fileSize - 26, 26);
        footer = tail.find("TRUEVISION-XFILE") != std::string::npos;
    }
    if (!extMatch && !footer) return false;

    uint8_t h[18];
    if (!r.readAt(0, h, 18)) return false;
    int colorMapType = h[1];
    int imageType = h[2];
    static const std::set<int> validTypes = {1, 2, 3, 9, 10, 11};
    if (!validTypes.count(imageType)) return false;
    uint32_t cmapLength = le16(h + 5);
    int cmapDepth = h[7];
    uint32_t width = le16(h + 12), height = le16(h + 14);
    int bpp = h[16];
    int descriptor = h[17];
    if (width == 0 || height == 0) return false;
    if (bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return false;

    m.format = "tga";
    m.formatName = "Truevision TGA";
    m.width = width;
    m.height = height;
    m.bitsPerPixel = bpp;
    m.channels = (bpp + 7) / 8;
    m.bitDepth = (bpp == 16) ? 5 : 8;
    bool rle = imageType >= 9;
    m.compression = rle ? "rle" : "none";
    int baseType = rle ? imageType - 8 : imageType;
    m.colorType = (baseType == 1) ? "Palette"
                : (baseType == 3) ? "Grayscale"
                : (bpp == 32) ? "RGBA" : "RGB";
    int alphaBits = descriptor & 0x0F;
    m.hasAlpha = alphaBits > 0;
    m.detail("imageType", static_cast<long long>(imageType));
    m.detail("alphaBits", static_cast<long long>(alphaBits));
    m.detail("origin", std::string((descriptor & 0x20) ? "top" : "bottom") +
                       ((descriptor & 0x10) ? "-right" : "-left"));
    if (colorMapType == 1) {
        m.detail("colorMapEntries", static_cast<long long>(cmapLength));
        m.detail("colorMapDepth", static_cast<long long>(cmapDepth));
    }
    m.source = "builtin";
    return true;
}

static bool parseSgi(Reader& r, ImageInfo& m) {
    uint8_t h[512];
    size_t toRead = static_cast<size_t>(std::min<uint64_t>(r.fileSize, 512));
    if (toRead < 32 || !r.readAt(0, h, toRead)) return false;
    if (be16(h) != 474) return false;  // 0x01DA

    int storage = h[2];
    int bpc = h[3];
    int dimension = be16(h + 4);
    uint32_t xsize = be16(h + 6), ysize = be16(h + 8), zsize = be16(h + 10);
    if (xsize == 0 || ysize == 0 || zsize == 0 || zsize > 16) return false;
    if (bpc != 1 && bpc != 2) return false;

    m.format = "sgi";
    m.formatName = "SGI RGB";
    m.width = xsize;
    m.height = ysize;
    m.channels = zsize;
    m.bitDepth = bpc * 8;
    m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.compression = (storage == 1) ? "rle" : "none";
    m.colorType = (zsize == 1) ? "Grayscale"
                : (zsize == 2) ? "Grayscale+Alpha"
                : (zsize == 3) ? "RGB"
                : (zsize == 4) ? "RGBA" : "Unknown";
    m.hasAlpha = (zsize == 2 || zsize == 4);
    m.detail("dimension", static_cast<long long>(dimension));
    m.detail("pixMin", static_cast<long long>(be32(h + 12)));
    m.detail("pixMax", static_cast<long long>(be32(h + 16)));
    if (toRead >= 104) {
        std::string name(reinterpret_cast<const char*>(h + 24), 80);
        m.detail("imageName", cleanText(name));
    }
    if (toRead >= 108) {
        uint32_t cmap = be32(h + 104);
        static const char* names[] = {"normal", "dithered", "screen", "colormap"};
        if (cmap < 4) m.detail("colormap", std::string(names[cmap]));
    }
    m.source = "builtin";
    return true;
}

static bool parseBmp(Reader& r, ImageInfo& m) {
    uint8_t h[54];
    size_t toRead = static_cast<size_t>(std::min<uint64_t>(r.fileSize, 54));
    if (toRead < 26 || !r.readAt(0, h, toRead)) return false;
    if (h[0] != 'B' || h[1] != 'M') return false;
    uint32_t dibSize = le32(h + 14);

    m.format = "bmp";
    m.formatName = "Windows Bitmap";
    if (dibSize == 12) {  // BITMAPCOREHEADER
        m.width = le16(h + 18);
        m.height = le16(h + 20);
        m.bitsPerPixel = le16(h + 24);
        m.compression = "none";
        m.detail("dibHeader", std::string("core"));
    } else if (dibSize >= 40 && toRead >= 54) {
        int32_t w = static_cast<int32_t>(le32(h + 18));
        int32_t ht = static_cast<int32_t>(le32(h + 22));
        m.width = std::llabs(w);
        m.height = std::llabs(ht);
        m.detail("topDown", ht < 0);
        m.bitsPerPixel = le16(h + 28);
        uint32_t comp = le32(h + 30);
        static const std::map<uint32_t, std::string> names = {
            {0, "none"}, {1, "rle8"}, {2, "rle4"}, {3, "bitfields"},
            {4, "jpeg"}, {5, "png"}, {6, "alpha-bitfields"},
        };
        auto it = names.find(comp);
        m.compression = (it != names.end()) ? it->second
                                            : "code-" + std::to_string(comp);
        uint32_t colorsUsed = le32(h + 46);
        if (colorsUsed) m.detail("paletteEntries", static_cast<long long>(colorsUsed));
        int32_t ppmX = static_cast<int32_t>(le32(h + 38));
        int32_t ppmY = static_cast<int32_t>(le32(h + 42));
        if (ppmX > 0) m.dpiX = roundDpi(ppmX * 0.0254);
        if (ppmY > 0) m.dpiY = roundDpi(ppmY * 0.0254);
        m.detail("dibHeaderSize", static_cast<long long>(dibSize));
    } else {
        return false;
    }
    if (!m.width || *m.width == 0) return false;
    if (m.bitsPerPixel) {
        long long bpp = *m.bitsPerPixel;
        m.channels = (bpp >= 24) ? bpp / 8 : 1;
        m.bitDepth = (bpp >= 24) ? 8 : bpp;
        m.colorType = (bpp <= 8) ? "Palette"
                    : (bpp == 32) ? "RGBA" : "RGB";
        m.hasAlpha = (bpp == 32);
    }
    m.source = "builtin";
    return true;
}

static bool parseIco(Reader& r, ImageInfo& m) {
    uint8_t h[6];
    if (!r.readAt(0, h, 6)) return false;
    if (le16(h) != 0) return false;
    uint16_t type = le16(h + 2);
    if (type != 1 && type != 2) return false;
    uint16_t count = le16(h + 4);
    if (count == 0 || count > 256) return false;
    // Distinguish from other formats starting with 00 00: entries must fit.
    if (6 + static_cast<uint64_t>(count) * 16 > r.fileSize) return false;
    std::string ext = extensionOf(m.file);
    if (ext != "ico" && ext != "cur") return false;

    m.format = (type == 1) ? "ico" : "cur";
    m.formatName = (type == 1) ? "Windows Icon" : "Windows Cursor";
    m.frames = count;
    long long bestW = 0, bestH = 0, bestBpp = 0;
    std::string sizes;
    for (int i = 0; i < count; ++i) {
        uint8_t e[16];
        if (!r.readAt(6 + static_cast<uint64_t>(i) * 16, e, 16)) break;
        long long w = e[0] ? e[0] : 256;
        long long ht = e[1] ? e[1] : 256;
        long long bpp = (type == 1) ? le16(e + 6) : 32;
        if (!sizes.empty()) sizes += ",";
        sizes += std::to_string(w) + "x" + std::to_string(ht);
        if (w * ht > bestW * bestH) { bestW = w; bestH = ht; bestBpp = bpp; }
    }
    m.width = bestW;
    m.height = bestH;
    m.bitsPerPixel = bestBpp;
    m.channels = (bestBpp >= 24) ? bestBpp / 8 : 1;
    m.bitDepth = (bestBpp >= 24) ? 8 : bestBpp;
    m.colorType = (bestBpp <= 8) ? "Palette" : (bestBpp == 32) ? "RGBA" : "RGB";
    m.hasAlpha = (bestBpp == 32);
    m.compression = "none/png";
    m.detail("iconSizes", sizes);
    m.source = "builtin";
    return true;
}

static bool parseGif(Reader& r, ImageInfo& m) {
    uint8_t h[13];
    if (!r.readAt(0, h, 13)) return false;
    if (std::memcmp(h, "GIF87a", 6) != 0 && std::memcmp(h, "GIF89a", 6) != 0)
        return false;

    m.format = "gif";
    m.formatName = "Graphics Interchange Format";
    m.compression = "lzw";
    m.width = le16(h + 6);
    m.height = le16(h + 8);
    uint8_t packed = h[10];
    bool gct = (packed & 0x80) != 0;
    int colorRes = ((packed >> 4) & 0x07) + 1;
    int gctSize = gct ? (1 << ((packed & 0x07) + 1)) : 0;
    m.bitDepth = 8;
    m.detail("colorResolution", static_cast<long long>(colorRes));
    m.channels = 3;
    m.bitsPerPixel = 8;
    m.colorType = "Palette";
    m.detail("version", std::string(reinterpret_cast<const char*>(h + 3), 3));
    if (gctSize) m.detail("paletteEntries", static_cast<long long>(gctSize));

    uint64_t pos = 13 + static_cast<uint64_t>(gctSize) * 3;
    long long frames = 0;
    bool interlaced = false, transparent = false;
    std::optional<long long> loopCount;
    auto skipSubBlocks = [&](uint64_t p) -> uint64_t {
        while (p < r.fileSize) {
            uint8_t size = 0;
            if (!r.readAt(p, &size, 1)) return r.fileSize;
            ++p;
            if (size == 0) break;
            p += size;
        }
        return p;
    };
    for (int iter = 0; iter < 1000000 && pos < r.fileSize; ++iter) {
        uint8_t introducer = 0;
        if (!r.readAt(pos, &introducer, 1)) break;
        if (introducer == 0x3B) break;  // trailer
        if (introducer == 0x21) {       // extension
            uint8_t label = 0;
            if (!r.readAt(pos + 1, &label, 1)) break;
            if (label == 0xF9) {        // graphic control
                uint8_t gce[6];
                if (r.readAt(pos + 2, gce, 6) && (gce[1] & 0x01))
                    transparent = true;
            } else if (label == 0xFF) { // application
                std::string app = r.readStringAt(pos + 3, 11);
                if (app.rfind("NETSCAPE", 0) == 0) {
                    uint8_t sub[4];
                    if (r.readAt(pos + 14, sub, 4) && sub[0] == 3 && sub[1] == 1)
                        loopCount = le16(sub + 2);
                }
            }
            pos = skipSubBlocks(pos + 2);
        } else if (introducer == 0x2C) {  // image descriptor
            uint8_t desc[9];
            if (!r.readAt(pos + 1, desc, 9)) break;
            ++frames;
            uint8_t ipacked = desc[8];
            if (ipacked & 0x40) interlaced = true;
            uint64_t p = pos + 10;
            if (ipacked & 0x80) p += static_cast<uint64_t>(1 << ((ipacked & 0x07) + 1)) * 3;
            ++p;  // LZW minimum code size
            pos = skipSubBlocks(p);
        } else {
            break;
        }
    }
    if (frames > 0) m.frames = frames;
    m.detail("animated", frames > 1);
    m.detail("interlaced", interlaced);
    if (loopCount) m.detail("loopCount", *loopCount);
    m.hasAlpha = transparent;
    m.source = "builtin";
    return true;
}

static bool parseWebP(Reader& r, ImageInfo& m) {
    uint8_t h[12];
    if (!r.readAt(0, h, 12)) return false;
    if (std::memcmp(h, "RIFF", 4) != 0 || std::memcmp(h + 8, "WEBP", 4) != 0)
        return false;

    m.format = "webp";
    m.formatName = "WebP";
    m.bitDepth = 8;
    bool alpha = false, animated = false;
    long long frames = 0;
    uint64_t pos = 12;
    bool seenImage = false;
    for (int iter = 0; iter < 100000 && pos + 8 <= r.fileSize; ++iter) {
        uint8_t hdr[8];
        if (!r.readAt(pos, hdr, 8)) break;
        std::string type = fourcc(hdr);
        uint32_t size = le32(hdr + 4);
        uint64_t body = pos + 8;
        if (body + size > r.fileSize) break;
        std::vector<uint8_t> b;
        auto load = [&](size_t maxLen) {
            return r.readBytes(body, std::min<size_t>(size, maxLen), b);
        };

        if (type == "VP8X" && load(10) && b.size() >= 10) {
            uint8_t flags = b[0];
            alpha = (flags & 0x10) != 0;
            animated = (flags & 0x02) != 0;
            m.width = (b[4] | (b[5] << 8) | (b[6] << 16)) + 1;
            m.height = (b[7] | (b[8] << 8) | (b[9] << 16)) + 1;
            seenImage = true;
            m.detail("extended", true);
            if (flags & 0x20) m.detail("hasIccProfile", true);
            if (flags & 0x08) m.detail("hasExif", true);
            if (flags & 0x04) m.detail("hasXmp", true);
        } else if (type == "VP8 " && load(10) && b.size() >= 10) {
            seenImage = true;
            m.compression = "vp8";
            if (b[3] == 0x9D && b[4] == 0x01 && b[5] == 0x2A) {
                m.width = le16(&b[6]) & 0x3FFF;
                m.height = le16(&b[8]) & 0x3FFF;
            }
        } else if (type == "VP8L" && load(5) && b.size() >= 5 && b[0] == 0x2F) {
            seenImage = true;
            m.compression = "vp8l";
            uint32_t bits = le32(&b[1]);
            m.width = (bits & 0x3FFF) + 1;
            m.height = ((bits >> 14) & 0x3FFF) + 1;
            alpha = ((bits >> 28) & 1) != 0;
        } else if (type == "ALPH") {
            alpha = true;
        } else if (type == "ANIM") {
            animated = true;
            if (load(6) && b.size() >= 6)
                m.detail("loopCount", static_cast<long long>(le16(&b[4])));
        } else if (type == "ANMF") {
            ++frames;
        } else if (type == "EXIF" && load(65536)) {
            int ori = exifOrientation(b.data(), b.size());
            if (ori) m.orientation = ori;
        }
        pos = body + size + (size & 1);
    }
    if (!seenImage) return false;
    if (m.compression.empty()) m.compression = animated ? "vp8/vp8l" : "vp8";
    m.hasAlpha = alpha;
    m.channels = alpha ? 4 : 3;
    m.colorType = alpha ? "RGBA" : "RGB";
    m.bitsPerPixel = *m.bitDepth * *m.channels;
    if (animated) {
        m.detail("animated", true);
        if (frames > 0) m.frames = frames;
    }
    m.source = "builtin";
    return true;
}

static bool parsePsd(Reader& r, ImageInfo& m) {
    uint8_t h[26];
    if (!r.readAt(0, h, 26)) return false;
    if (std::memcmp(h, "8BPS", 4) != 0) return false;
    uint16_t version = be16(h + 4);
    if (version != 1 && version != 2) return false;

    m.format = (version == 2) ? "psb" : "psd";
    m.formatName = (version == 2) ? "Photoshop Big Document" : "Photoshop Document";
    m.channels = be16(h + 12);
    m.height = be32(h + 14);
    m.width = be32(h + 18);
    m.bitDepth = be16(h + 22);
    uint16_t mode = be16(h + 24);
    static const std::map<uint16_t, std::string> modes = {
        {0, "Bitmap"}, {1, "Grayscale"}, {2, "Indexed"}, {3, "RGB"},
        {4, "CMYK"}, {7, "Multichannel"}, {8, "Duotone"}, {9, "Lab"},
    };
    auto it = modes.find(mode);
    m.colorType = (it != modes.end()) ? it->second : "Unknown";
    if (m.bitDepth && m.channels) m.bitsPerPixel = *m.bitDepth * *m.channels;
    // Alpha: channels beyond the color mode's own count.
    long long colorChannels = (mode == 3 || mode == 9) ? 3
                            : (mode == 4) ? 4 : 1;
    m.hasAlpha = m.channels && *m.channels > colorChannels;

    // Skip color mode data, image resources, layer/mask info to reach
    // the image data compression field.
    uint64_t pos = 26;
    auto skipSection = [&](bool wide) -> bool {
        if (wide) {
            uint8_t buf[8];
            if (!r.readAt(pos, buf, 8)) return false;
            pos += 8 + be64(buf);
        } else {
            uint8_t buf[4];
            if (!r.readAt(pos, buf, 4)) return false;
            pos += 4 + be32(buf);
        }
        return pos <= r.fileSize;
    };
    if (skipSection(false) && skipSection(false) && skipSection(version == 2)) {
        uint8_t buf[2];
        if (r.readAt(pos, buf, 2)) {
            static const char* names[] = {"none", "rle", "zip", "zip-prediction"};
            uint16_t comp = be16(buf);
            m.compression = (comp < 4) ? names[comp]
                                       : "code-" + std::to_string(comp);
        }
    }
    m.source = "builtin";
    return true;
}

// AVIF / HEIF / HEIC (ISO BMFF): find ispe + pixi in meta>iprp>ipco.
static bool parseHeif(Reader& r, ImageInfo& m) {
    uint8_t h[16];
    if (!r.readAt(0, h, 16)) return false;
    if (std::memcmp(h + 4, "ftyp", 4) != 0) return false;
    std::string brand = fourcc(h + 8);
    static const std::map<std::string, std::pair<std::string, std::string>> brands = {
        {"avif", {"avif", "AVIF"}}, {"avis", {"avif", "AVIF (sequence)"}},
        {"heic", {"heic", "HEIC"}}, {"heix", {"heic", "HEIC"}},
        {"hevc", {"heic", "HEIC (sequence)"}}, {"mif1", {"heif", "HEIF"}},
        {"mif2", {"heif", "HEIF"}}, {"msf1", {"heif", "HEIF (sequence)"}},
    };
    auto bit = brands.find(brand);
    if (bit == brands.end()) return false;
    m.format = bit->second.first;
    m.formatName = bit->second.second;
    m.compression = (m.format == "avif") ? "av1" : "hevc";
    m.detail("majorBrand", brand);

    uint32_t primaryId = 0;
    std::vector<ImageInfo> properties;
    std::map<uint32_t, std::vector<unsigned>> associations;
    std::function<void(uint64_t, uint64_t, const std::string&)> scan =
        [&](uint64_t start, uint64_t end, const std::string& parent) {
            uint64_t pos = start;
            while (pos <= end && end - pos >= 8) {
                uint8_t hdr[8];
                if (!r.readAt(pos, hdr, 8)) return;
                uint64_t size = be32(hdr);
                std::string type = fourcc(hdr + 4);
                uint64_t headerLen = 8;
                if (size == 1) {
                    uint8_t ext[8];
                    if (end - pos < 16 || !r.readAt(pos + 8, ext, 8)) return;
                    size = be64(ext);
                    headerLen = 16;
                } else if (size == 0) {
                    size = end - pos;
                }
                if (size < headerLen || size > end - pos) return;
                uint64_t body = pos + headerLen;
                uint64_t boxEnd = pos + size;
                if (parent.empty() && type == "meta" && boxEnd - body >= 4) {
                    scan(body + 4, boxEnd, type);
                } else if ((parent == "meta" && type == "iprp") ||
                           (parent == "iprp" && type == "ipco")) {
                    scan(body, boxEnd, type);
                } else if (parent == "meta" && type == "pitm") {
                    uint8_t b[8];
                    if (boxEnd - body >= 6 && r.readAt(body, b, 6)) {
                        if (b[0] == 0) primaryId = be16(b + 4);
                        if (b[0] == 1 && boxEnd - body >= 8 && r.readAt(body, b, 8))
                            primaryId = be32(b + 4);
                    }
                } else if (parent == "iprp" && type == "ipma") {
                    uint8_t b[8];
                    if (boxEnd - body < 8 || !r.readAt(body, b, 8) || b[0] > 1)
                        return;
                    const unsigned idSize = b[0] == 0 ? 2 : 4;
                    const unsigned indexSize = (b[3] & 1) ? 2 : 1;
                    const uint32_t entries = be32(b + 4);
                    uint64_t offset = body + 8;
                    for (uint32_t i = 0; i < entries; ++i) {
                        if (boxEnd - offset < idSize + 1 ||
                            !r.readAt(offset, b, idSize + 1)) return;
                        uint32_t id = idSize == 2 ? be16(b) : be32(b);
                        unsigned count = b[idSize];
                        offset += idSize + 1;
                        if (boxEnd - offset < count * indexSize) return;
                        auto& indices = associations[id];
                        for (unsigned j = 0; j < count; ++j) {
                            if (!r.readAt(offset, b, indexSize)) return;
                            unsigned index = indexSize == 2 ? be16(b) & 0x7fff : b[0] & 0x7f;
                            if (index) indices.push_back(index);
                            offset += indexSize;
                        }
                    }
                } else if (parent == "ipco") {
                    ImageInfo& property = properties.emplace_back();
                    uint8_t b[12];
                    if (type == "ispe" && boxEnd - body >= 12 && r.readAt(body, b, 12)) {
                        property.width = be32(b + 4);
                        property.height = be32(b + 8);
                    } else if (type == "pixi" && boxEnd - body >= 6 &&
                               r.readAt(body, b, 6) && b[4] && boxEnd - body >= 5u + b[4]) {
                        property.channels = b[4];
                        property.bitDepth = b[5];
                    } else if (type == "irot" && boxEnd - body >= 1 && r.readAt(body, b, 1)) {
                        property.detail("rotationDegrees", static_cast<long long>((b[0] & 3) * 90));
                    } else if (type == "colr") {
                        property.detail("hasColorBox", true);
                    }
                }
                pos += size;
            }
        };
    scan(0, r.fileSize, "");
    auto primary = associations.find(primaryId);
    if (!primaryId || primary == associations.end()) return false;
    for (unsigned index : primary->second) {
        if (index > properties.size()) return false;
        const ImageInfo& property = properties[index - 1];
        if (property.width && property.height) {
            m.width = property.width;
            m.height = property.height;
        }
        if (property.channels) {
            m.channels = property.channels;
            m.bitDepth = property.bitDepth;
        }
        m.details.insert(m.details.end(), property.details.begin(), property.details.end());
    }
    if (!m.width || !m.height) return false;
    if (!m.channels) m.channels = 3;
    if (!m.bitDepth) m.bitDepth = 8;
    m.colorType = (*m.channels == 4) ? "RGBA" : (*m.channels == 1) ? "Grayscale" : "RGB";
    m.hasAlpha = (*m.channels == 4);
    m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.source = "builtin";
    return true;
}

static bool parsePnm(Reader& r, ImageInfo& m) {
    std::string head = r.readStringAt(0, std::min<uint64_t>(r.fileSize, 4096));
    if (head.size() < 2 || head[0] != 'P') return false;
    char kind = head[1];
    if (kind < '1' || kind > '7') return false;
    if (head.size() > 2 && !std::isspace(static_cast<unsigned char>(head[2])))
        return false;

    if (kind == '7') {  // PAM
        std::map<std::string, std::string> fields;
        std::stringstream ss(head);
        std::string line;
        while (std::getline(ss, line)) {
            line = trim(line);
            if (line == "ENDHDR") break;
            std::stringstream ls(line);
            std::string k, v;
            if (ls >> k >> v) fields[k] = v;
        }
        if (!fields.count("WIDTH") || !fields.count("HEIGHT")) return false;
        m.format = "pam";
        m.formatName = "Portable Arbitrary Map";
        m.width = parseInt(fields["WIDTH"]);
        m.height = parseInt(fields["HEIGHT"]);
        m.channels = parseInt(fields["DEPTH"]);
        long long maxval = parseInt(fields["MAXVAL"]).value_or(255);
        m.bitDepth = (maxval <= 1) ? 1 : (maxval <= 255) ? 8 : 16;
        m.colorType = fields.count("TUPLTYPE") ? fields["TUPLTYPE"] : "Unknown";
        m.hasAlpha = m.colorType.find("ALPHA") != std::string::npos;
        m.compression = "none";
        if (m.bitDepth && m.channels) m.bitsPerPixel = *m.bitDepth * *m.channels;
        m.source = "builtin";
        return true;
    }

    // Tokenise header, skipping comments.
    std::vector<std::string> tokens;
    size_t i = 2;
    while (i < head.size() && tokens.size() < 4) {
        char c = head[i];
        if (c == '#') {
            while (i < head.size() && head[i] != '\n') ++i;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
        } else {
            size_t start = i;
            while (i < head.size() &&
                   !std::isspace(static_cast<unsigned char>(head[i]))) ++i;
            tokens.push_back(head.substr(start, i - start));
        }
    }
    if (tokens.size() < 2) return false;
    m.width = parseInt(tokens[0]);
    m.height = parseInt(tokens[1]);
    if (!m.width || !m.height) return false;

    static const std::map<char, std::pair<std::string, std::string>> kinds = {
        {'1', {"pbm", "Portable Bitmap"}}, {'2', {"pgm", "Portable Graymap"}},
        {'3', {"ppm", "Portable Pixmap"}}, {'4', {"pbm", "Portable Bitmap"}},
        {'5', {"pgm", "Portable Graymap"}}, {'6', {"ppm", "Portable Pixmap"}},
    };
    auto it = kinds.find(kind);
    m.format = it->second.first;
    m.formatName = it->second.second;
    m.compression = "none";
    m.detail("encoding", std::string(kind <= '3' ? "ascii" : "binary"));
    if (kind == '1' || kind == '4') {
        m.channels = 1;
        m.bitDepth = 1;
        m.colorType = "Bitmap";
    } else {
        long long maxval = tokens.size() >= 3 ? parseInt(tokens[2]).value_or(255) : 255;
        m.bitDepth = (maxval <= 255) ? 8 : 16;
        m.channels = (kind == '3' || kind == '6') ? 3 : 1;
        m.colorType = (*m.channels == 3) ? "RGB" : "Grayscale";
        m.detail("maxValue", maxval);
    }
    m.hasAlpha = false;
    if (m.bitDepth && m.channels) m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.source = "builtin";
    return true;
}

static bool parseExr(Reader& r, ImageInfo& m) {
    uint8_t h[8];
    if (!r.readAt(0, h, 8)) return false;
    if (le32(h) != 20000630) return false;  // 0x762F3101

    m.format = "exr";
    m.formatName = "OpenEXR";
    uint64_t pos = 8;
    auto readCString = [&](uint64_t p, std::string& out) -> uint64_t {
        out.clear();
        while (p < r.fileSize && out.size() < 256) {
            uint8_t c = 0;
            if (!r.readAt(p, &c, 1)) return r.fileSize;
            ++p;
            if (c == 0) break;
            out += static_cast<char>(c);
        }
        return p;
    };
    std::string channelNames;
    long long channelCount = 0;
    int channelBitDepth = 16;
    for (int iter = 0; iter < 1000 && pos < r.fileSize; ++iter) {
        std::string name, type;
        pos = readCString(pos, name);
        if (name.empty()) break;  // end of header
        pos = readCString(pos, type);
        uint8_t sizeBuf[4];
        if (!r.readAt(pos, sizeBuf, 4)) return false;
        uint32_t size = le32(sizeBuf);
        pos += 4;
        std::vector<uint8_t> b;
        r.readBytes(pos, std::min<uint32_t>(size, 65536), b);

        if (name == "dataWindow" && b.size() >= 16) {
            int32_t xmin = static_cast<int32_t>(le32(&b[0]));
            int32_t ymin = static_cast<int32_t>(le32(&b[4]));
            int32_t xmax = static_cast<int32_t>(le32(&b[8]));
            int32_t ymax = static_cast<int32_t>(le32(&b[12]));
            m.width = static_cast<long long>(xmax) - xmin + 1;
            m.height = static_cast<long long>(ymax) - ymin + 1;
        } else if (name == "displayWindow" && b.size() >= 16) {
            m.detail("displayWidth",
                     static_cast<long long>(static_cast<int32_t>(le32(&b[8]))) -
                         static_cast<int32_t>(le32(&b[0])) + 1);
            m.detail("displayHeight",
                     static_cast<long long>(static_cast<int32_t>(le32(&b[12]))) -
                         static_cast<int32_t>(le32(&b[4])) + 1);
        } else if (name == "channels") {
            size_t p = 0;
            while (p < b.size() && b[p] != 0) {
                std::string chName;
                while (p < b.size() && b[p] != 0) chName += static_cast<char>(b[p++]);
                ++p;  // NUL
                if (p + 16 > b.size()) break;
                int pixelType = static_cast<int32_t>(le32(&b[p]));
                channelBitDepth = (pixelType == 1) ? 16 : 32;
                if (!channelNames.empty()) channelNames += ",";
                channelNames += chName;
                ++channelCount;
                p += 16;
            }
        } else if (name == "compression" && !b.empty()) {
            static const char* names[] = {"none", "rle", "zips", "zip", "piz",
                                          "pxr24", "b44", "b44a", "dwaa", "dwab"};
            m.compression = (b[0] < 10) ? names[b[0]]
                                        : "code-" + std::to_string(b[0]);
        } else if (name == "lineOrder" && !b.empty()) {
            static const char* names[] = {"increasing-y", "decreasing-y", "random-y"};
            if (b[0] < 3) m.detail("lineOrder", std::string(names[b[0]]));
        } else if (name == "pixelAspectRatio" && b.size() >= 4) {
            float f;
            uint32_t u = le32(&b[0]);
            std::memcpy(&f, &u, 4);
            m.detail("pixelAspectRatio", static_cast<double>(f));
        }
        pos += size;
    }
    if (!m.width || !m.height) return false;
    m.channels = channelCount;
    m.bitDepth = channelBitDepth;
    if (channelCount) m.bitsPerPixel = *m.bitDepth * channelCount;
    m.detail("channelNames", channelNames);
    m.hasAlpha = channelNames.find('A') != std::string::npos;
    m.colorType = (channelCount >= 3) ? "RGB" : "Grayscale";
    if (m.hasAlpha && channelCount >= 4) m.colorType = "RGBA";
    m.source = "builtin";
    return true;
}

static bool parseHdr(Reader& r, ImageInfo& m) {
    std::string head = r.readStringAt(0, std::min<uint64_t>(r.fileSize, 8192));
    if (head.rfind("#?RADIANCE", 0) != 0 && head.rfind("#?RGBE", 0) != 0)
        return false;
    m.format = "hdr";
    m.formatName = "Radiance HDR";
    m.compression = "rle-rgbe";
    m.channels = 3;
    m.bitDepth = 8;
    m.bitsPerPixel = 32;
    m.colorType = "RGB";
    m.hasAlpha = false;

    std::stringstream ss(head);
    std::string line;
    bool inHeader = true;
    while (std::getline(ss, line)) {
        line = trim(line);
        if (inHeader) {
            if (line.empty()) { inHeader = false; continue; }
            if (line.rfind("FORMAT=", 0) == 0) {
                std::string fmt = line.substr(7);
                m.detail("format", fmt);
                if (fmt.find("xyze") != std::string::npos) {
                    m.channels = 4;
                    m.colorType = "XYZ";
                }
            } else if (line.rfind("EXPOSURE=", 0) == 0) {
                if (auto v = parseDouble(line.substr(9))) m.detail("exposure", *v);
            }
            continue;
        }
        // Resolution line, e.g. "-Y 1080 +X 1920".
        std::stringstream ls(line);
        std::string a, b;
        long long av = 0, bv = 0;
        if (ls >> a >> av >> b >> bv) {
            auto assign = [&](const std::string& axis, long long v) {
                if (axis == "+X" || axis == "-X") m.width = v;
                if (axis == "+Y" || axis == "-Y") m.height = v;
            };
            assign(a, av);
            assign(b, bv);
            m.detail("orientationAxes", a + " " + b);
        }
        break;
    }
    if (!m.width || !m.height) return false;
    m.source = "builtin";
    return true;
}

static bool parseQoi(Reader& r, ImageInfo& m) {
    uint8_t h[14];
    if (!r.readAt(0, h, 14)) return false;
    if (std::memcmp(h, "qoif", 4) != 0) return false;
    m.format = "qoi";
    m.formatName = "Quite OK Image";
    m.compression = "qoi";
    m.width = be32(h + 4);
    m.height = be32(h + 8);
    m.channels = h[12];
    m.bitDepth = 8;
    m.bitsPerPixel = 8 * *m.channels;
    m.colorType = (*m.channels == 4) ? "RGBA" : "RGB";
    m.hasAlpha = (*m.channels == 4);
    m.detail("colorspace", std::string(h[13] == 0 ? "sRGB" : "linear"));
    m.source = "builtin";
    return true;
}

static bool parseDds(Reader& r, ImageInfo& m) {
    uint8_t h[128];
    if (!r.readAt(0, h, 128)) return false;
    if (std::memcmp(h, "DDS ", 4) != 0) return false;
    m.format = "dds";
    m.formatName = "DirectDraw Surface";
    m.height = le32(h + 12);
    m.width = le32(h + 16);
    uint32_t mipmaps = le32(h + 28);
    if (mipmaps > 1) m.detail("mipmapLevels", static_cast<long long>(mipmaps));
    uint32_t pfFlags = le32(h + 80);
    if (pfFlags & 0x4) {  // DDPF_FOURCC
        std::string four = fourcc(h + 84);
        m.compression = toLower(trim(four));
        m.detail("fourCC", four);
        m.channels = 4;
        m.bitDepth = 8;
        m.colorType = "RGBA";
        m.hasAlpha = (four != "DXT1");
    } else {
        uint32_t rgbBits = le32(h + 88);
        m.bitsPerPixel = rgbBits;
        m.channels = rgbBits / 8;
        m.bitDepth = 8;
        m.compression = "none";
        m.colorType = (rgbBits == 32) ? "RGBA" : "RGB";
        m.hasAlpha = (pfFlags & 0x1) != 0;
    }
    if (m.bitDepth && m.channels && !m.bitsPerPixel)
        m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.source = "builtin";
    return m.width.has_value() && *m.width > 0;
}

static bool parsePcx(Reader& r, ImageInfo& m) {
    std::string ext = extensionOf(m.file);
    if (ext != "pcx") return false;
    uint8_t h[128];
    if (!r.readAt(0, h, 128)) return false;
    if (h[0] != 0x0A) return false;
    m.format = "pcx";
    m.formatName = "PC Paintbrush";
    m.compression = (h[2] == 1) ? "rle" : "none";
    m.bitDepth = h[3];
    uint32_t xmin = le16(h + 4), ymin = le16(h + 6);
    uint32_t xmax = le16(h + 8), ymax = le16(h + 10);
    m.width = static_cast<long long>(xmax) - xmin + 1;
    m.height = static_cast<long long>(ymax) - ymin + 1;
    uint32_t hdpi = le16(h + 12), vdpi = le16(h + 14);
    if (hdpi) m.dpiX = hdpi;
    if (vdpi) m.dpiY = vdpi;
    m.channels = h[65];
    if (m.bitDepth && m.channels) m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.colorType = (*m.channels == 3) ? "RGB" : (*m.channels == 1) ? "Palette" : "Unknown";
    m.hasAlpha = false;
    m.detail("version", static_cast<long long>(h[1]));
    m.source = "builtin";
    return *m.width > 0 && *m.height > 0;
}

static bool parseXbmXpm(Reader& r, ImageInfo& m) {
    std::string ext = extensionOf(m.file);
    if (ext != "xbm" && ext != "xpm") return false;
    std::string head = r.readStringAt(0, std::min<uint64_t>(r.fileSize, 8192));
    if (ext == "xbm") {
        auto findDefine = [&](const std::string& suffix) -> std::optional<long long> {
            size_t pos = head.find("_" + suffix);
            if (pos == std::string::npos) return std::nullopt;
            std::stringstream ss(head.substr(pos + suffix.size() + 1));
            long long v;
            if (ss >> v) return v;
            return std::nullopt;
        };
        m.width = findDefine("width");
        m.height = findDefine("height");
        if (!m.width || !m.height) return false;
        m.format = "xbm";
        m.formatName = "X Bitmap";
        m.channels = 1;
        m.bitDepth = 1;
        m.bitsPerPixel = 1;
        m.colorType = "Bitmap";
        m.hasAlpha = false;
        m.compression = "none";
    } else {
        size_t q1 = head.find('"');
        if (q1 == std::string::npos) return false;
        size_t q2 = head.find('"', q1 + 1);
        if (q2 == std::string::npos) return false;
        std::stringstream ss(head.substr(q1 + 1, q2 - q1 - 1));
        long long w = 0, ht = 0, colors = 0, chars = 0;
        if (!(ss >> w >> ht >> colors >> chars)) return false;
        m.format = "xpm";
        m.formatName = "X Pixmap";
        m.width = w;
        m.height = ht;
        m.channels = 3;
        m.bitDepth = 8;
        m.bitsPerPixel = 24;
        m.colorType = "Palette";
        m.detail("paletteEntries", colors);
        m.compression = "none";
    }
    m.source = "builtin";
    return true;
}

static bool parseSvg(Reader& r, ImageInfo& m) {
    std::string ext = extensionOf(m.file);
    if (ext != "svg" && ext != "svgz") return false;
    if (ext == "svgz") return false;  // gzipped; ffprobe fallback may handle
    std::string head = r.readStringAt(0, std::min<uint64_t>(r.fileSize, 65536));
    size_t svgPos = head.find("<svg");
    if (svgPos == std::string::npos) return false;
    size_t tagEnd = head.find('>', svgPos);
    if (tagEnd == std::string::npos) return false;
    std::string tag = head.substr(svgPos, tagEnd - svgPos);

    auto attr = [&](const std::string& name) -> std::string {
        size_t p = tag.find(name + "=");
        if (p == std::string::npos) return "";
        p += name.size() + 1;
        if (p < tag.size() && (tag[p] == '"' || tag[p] == '\'')) {
            size_t e = tag.find(tag[p], p + 1);
            if (e != std::string::npos) return tag.substr(p + 1, e - p - 1);
        }
        return "";
    };
    auto numericAttr = [&](const std::string& name) -> std::optional<long long> {
        std::string v = attr(name);
        if (v.empty()) return std::nullopt;
        auto d = parseDouble(v);
        if (!d) return std::nullopt;
        // Only plain numbers / px are treated as pixels.
        std::string rest = trim(v.substr(std::to_string(static_cast<long long>(*d)).size()));
        if (!rest.empty() && rest != "px" && rest.rfind(".", 0) != 0)
            return std::nullopt;
        return static_cast<long long>(std::llround(*d));
    };

    m.format = "svg";
    m.formatName = "Scalable Vector Graphics";
    m.width = numericAttr("width");
    m.height = numericAttr("height");
    std::string viewBox = attr("viewBox");
    if (!viewBox.empty()) {
        m.detail("viewBox", viewBox);
        if (!m.width || !m.height) {
            std::stringstream ss(viewBox);
            double x = 0, y = 0, w = 0, ht = 0;
            if (ss >> x >> y >> w >> ht) {
                if (!m.width) m.width = static_cast<long long>(std::llround(w));
                if (!m.height) m.height = static_cast<long long>(std::llround(ht));
            }
        }
    }
    m.detail("vector", true);
    m.compression = "none";
    m.source = "builtin";
    return true;
}

static bool probeBuiltin(ImageInfo& m, std::string& err) {
    Reader r;
    if (!r.open(m.file)) {
        err = "cannot open file";
        return false;
    }
    using Parser = bool (*)(Reader&, ImageInfo&);
    static const Parser parsers[] = {
        parsePng, parseJpeg, parseJpeg2000, parseTiff, parseSgi,
        parseBmp, parseGif, parseWebP, parsePsd, parseHeif,
        parseExr, parseHdr, parseQoi, parseDds, parsePnm,
        parseIco, parseTga, parsePcx, parseXbmXpm, parseSvg,
    };
    for (Parser p : parsers) {
        ImageInfo trial = m;
        trial.details.clear();
        if (p(r, trial)) {
            m = trial;
            return true;
        }
    }
    err = "unsupported or unrecognised image file";
    return false;
}

// ---------------------------------------------------------------------------
// ffprobe fallback (for formats the built-in parsers do not know)
// ---------------------------------------------------------------------------

#ifdef _WIN32
static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        s.data(), n, nullptr, nullptr);
    return s;
}
#endif

static int runCapture(const std::vector<std::string>& args, std::string& output) {
    output.clear();
#ifdef _WIN32
    std::wstring cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) cmd += L" ";
        cmd += L"\"";
        std::wstring a = utf8ToWide(args[i]);
        size_t backslashes = 0;
        for (wchar_t c : a) {
            if (c == L'\\') {
                ++backslashes;
                continue;
            }
            cmd.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
            cmd += c;
            backslashes = 0;
        }
        cmd.append(backslashes * 2, L'\\');
        cmd += L"\"";
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0)) return -1;
    if (!SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return -1;
    }
    HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (input == INVALID_HANDLE_VALUE) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return -1;
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input;
    startup.hStdOutput = writePipe;
    startup.hStdError = writePipe;
    PROCESS_INFORMATION process{};
    std::wstring executable = utf8ToWide(args.front());
    BOOL started = CreateProcessW(executable.c_str(), cmd.data(), nullptr, nullptr,
                                  TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    CloseHandle(input);
    CloseHandle(writePipe);
    if (!started) {
        CloseHandle(readPipe);
        return -1;
    }
    CloseHandle(process.hThread);
    char buf[4096];
    DWORD count = 0;
    while (ReadFile(readPipe, buf, sizeof(buf), &count, nullptr))
        output.append(buf, count);
    const DWORD readError = GetLastError();
    CloseHandle(readPipe);
    DWORD exitCode = 0;
    bool finished = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hProcess);
    return finished && readError == ERROR_BROKEN_PIPE ? static_cast<int>(exitCode) : -1;
#else
    std::string cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) cmd += " ";
        cmd += "'";
        for (char c : args[i]) {
            if (c == '\'') cmd += "'\\''";
            else cmd += c;
        }
        cmd += "'";
    }
    cmd += " 2>&1";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return -1;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), pipe)) output += buf;
    int status = pclose(pipe);
    if (status == -1) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

static std::string findFfprobe(const std::string& explicitPath,
                               const std::string& argv0) {
    auto isFile = [](const fs::path& p) {
        std::error_code ec;
        return fs::is_regular_file(p, ec);
    };
    if (!explicitPath.empty())
        return isFile(pathFromUtf8(explicitPath)) ? explicitPath : "";

    std::vector<std::string> names = {"ffprobe"};
#ifdef _WIN32
    names = {"ffprobe.exe", "ffprobe"};
#endif
    std::vector<fs::path> dirs;
#ifdef _WIN32
    wchar_t exePath[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0)
        dirs.push_back(fs::path(exePath).parent_path());
#endif
    if (!argv0.empty()) {
        fs::path p = pathFromUtf8(argv0);
        if (p.has_parent_path()) dirs.push_back(p.parent_path());
    }
#ifdef _WIN32
    std::string pathEnv;
    {
        DWORD len = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        if (len > 0) {
            std::wstring buf(len, L'\0');
            DWORD got = GetEnvironmentVariableW(L"PATH", buf.data(), len);
            if (got > 0 && got < len) {
                buf.resize(got);
                pathEnv = wideToUtf8(buf);
            }
        }
    }
    const char sep = ';';
#else
    const char* pathEnvC = std::getenv("PATH");
    std::string pathEnv = pathEnvC ? pathEnvC : "";
    const char sep = ':';
#endif
    if (!pathEnv.empty()) {
        std::stringstream ss(pathEnv);
        std::string dir;
        while (std::getline(ss, dir, sep))
            if (!dir.empty()) dirs.push_back(pathFromUtf8(dir));
    }
    for (const auto& d : dirs)
        for (const auto& n : names) {
            fs::path cand = d / n;
            if (isFile(cand)) return pathToUtf8(cand);
        }
    return "";
}

static bool probeWithFfprobe(const std::string& ffprobe, ImageInfo& m,
                             std::string& err) {
    std::vector<std::string> args = {
        ffprobe, "-v", "error",
        "-show_entries",
        "stream=codec_name,codec_type,width,height,pix_fmt,"
        "bits_per_raw_sample,nb_frames:format=format_name,size",
        "-of", "default=noprint_wrappers=0",
        "--", m.file,
    };
    std::string out;
    int code = runCapture(args, out);
    if (code != 0) {
        err = trim(out);
        size_t nlPos = err.find('\n');
        if (nlPos != std::string::npos) err = trim(err.substr(0, nlPos));
        if (!err.empty() && err.front() == '[') {
            size_t close = err.find("] ");
            if (close != std::string::npos) err = err.substr(close + 2);
        }
        if (err.empty())
            err = "ffprobe failed (exit code " + std::to_string(code) + ")";
        return false;
    }

    std::map<std::string, std::string> stream, fmt;
    std::string section;
    std::stringstream ss(out);
    std::string line;
    while (std::getline(ss, line)) {
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[') {
            section = (line.rfind("[/", 0) == 0)
                          ? ""
                          : line.substr(1, line.size() - 2);
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (section == "STREAM") {
            if (stream.count(k) == 0) stream[k] = v;  // first stream wins
        } else if (section == "FORMAT") {
            fmt[k] = v;
        }
    }
    if (!stream.count("width")) {
        err = "no image stream found";
        return false;
    }
    m.width = parseInt(stream["width"]);
    m.height = parseInt(stream["height"]);
    m.compression = stream["codec_name"];
    m.bitDepth = parseInt(stream["bits_per_raw_sample"]);
    if (auto frames = parseInt(stream["nb_frames"]))
        if (*frames > 1) m.frames = frames;
    std::string pixFmt = stream["pix_fmt"];
    if (!pixFmt.empty() && pixFmt != "N/A") {
        m.detail("pixFmt", pixFmt);
        bool alpha = pixFmt.find('a') != std::string::npos &&
                     pixFmt.find("gray") == std::string::npos;
        if (pixFmt.rfind("gray", 0) == 0) {
            m.colorType = "Grayscale";
            m.channels = 1;
            m.hasAlpha = false;
        } else if (pixFmt.find("pal") != std::string::npos) {
            m.colorType = "Palette";
            m.channels = 1;
        } else {
            m.channels = alpha ? 4 : 3;
            m.colorType = alpha ? "RGBA" : "RGB";
            m.hasAlpha = alpha;
        }
    }
    if (m.bitDepth && m.channels) m.bitsPerPixel = *m.bitDepth * *m.channels;
    m.detail("ffprobeFormat", fmt["format_name"]);
    m.source = "ffprobe";
    return true;
}

// ---------------------------------------------------------------------------
// Expanding arguments: files, directories, wildcards
// ---------------------------------------------------------------------------

static bool isImageExtension(const std::string& ext) {
    static const std::set<std::string> exts = {
        "png", "apng", "jpg", "jpeg", "jpe", "jfif", "jp2", "j2k", "jxl",
        "tif", "tiff", "tga", "icb", "vda", "vst", "sgi", "rgb", "rgba",
        "bw", "int", "inta", "bmp", "dib", "gif", "webp", "psd", "psb",
        "avif", "heic", "heif", "hif", "ico", "cur", "pbm", "pgm", "ppm",
        "pam", "pnm", "exr", "hdr", "qoi", "dds", "pcx", "xbm", "xpm",
        "svg", "dng", "cr2", "nef", "arw", "orf", "rw2", "raf",
    };
    return exts.count(ext) > 0;
}

static bool wildcardMatch(const std::string& pat, const std::string& text) {
    size_t p = 0, t = 0;
    size_t starP = std::string::npos, starT = 0;
    auto lower = [](char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    };
    while (t < text.size()) {
        if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(text[t]))) {
            ++p; ++t;
        } else if (p < pat.size() && pat[p] == '*') {
            starP = p++;
            starT = t;
        } else if (starP != std::string::npos) {
            p = starP + 1;
            t = ++starT;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

struct ExpandResult {
    std::vector<std::string> files;
    std::string error;
};

static void collectFromDir(const fs::path& dir, bool recursive,
                           const std::string& pattern,
                           std::vector<std::string>& out) {
    std::error_code ec;
    auto consider = [&](const fs::path& p) {
        std::string name = pathToUtf8(p.filename());
        bool match = pattern.empty() ? isImageExtension(extensionOf(name))
                                     : wildcardMatch(pattern, name);
        if (match) out.push_back(pathToUtf8(p));
    };
    if (recursive) {
        for (auto it = fs::recursive_directory_iterator(dir, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it->is_regular_file(ec)) consider(it->path());
        }
    } else {
        for (auto it = fs::directory_iterator(dir, ec);
             it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it->is_regular_file(ec)) consider(it->path());
        }
    }
}

static ExpandResult expandArg(const std::string& arg, bool recursive) {
    ExpandResult res;
    fs::path p = pathFromUtf8(arg);
    std::error_code ec;
    bool hasWildcard = arg.find('*') != std::string::npos ||
                       arg.find('?') != std::string::npos;
    if (!hasWildcard) {
        if (fs::is_directory(p, ec)) {
            collectFromDir(p, recursive, "", res.files);
            std::sort(res.files.begin(), res.files.end());
            if (res.files.empty()) res.error = "no image files found in directory";
            return res;
        }
        res.files.push_back(arg);
        return res;
    }
    fs::path dir = p.parent_path();
    std::string pattern = pathToUtf8(p.filename());
    if (dir.empty()) dir = ".";
    if (!fs::is_directory(dir, ec)) {
        res.error = "directory not found: " + pathToUtf8(dir);
        return res;
    }
    collectFromDir(dir, recursive, pattern, res.files);
    std::sort(res.files.begin(), res.files.end());
    if (res.files.empty()) res.error = "no files match: " + arg;
    return res;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

static void printUsage(std::ostream& os) {
    os <<
"ImgSpec " << kVersion << " - still image file information as JSON\n"
"\n"
"Usage:\n"
"  imgspec [options] <file | directory | wildcard> [...]\n"
"\n"
"Options:\n"
"  -r, --recursive      Search directories recursively\n"
"      --compact        Compact JSON (default: pretty-printed)\n"
"      --pretty         Pretty-printed JSON\n"
"  -o, --output <file>  Write JSON to a file instead of stdout\n"
"      --stdin          Read file paths from stdin, one per line\n"
"      --ffprobe <path> Use this ffprobe executable as fallback\n"
"      --no-ffprobe     Use only the built-in parsers\n"
"  -h, --help           Show this help\n"
"      --version        Show version\n"
"\n"
"Examples:\n"
"  imgspec photo.jpg\n"
"  imgspec a.png b.tif c.tga d.sgi\n"
"  imgspec \"*.png\"\n"
"  imgspec -r D:\\Pictures\n"
"  imgspec --compact photo.jpg > info.json\n"
"\n"
"Built-in parsers cover png/apng, jpeg, jpeg2000, tiff/bigtiff, tga, sgi,\n"
"bmp, gif, webp, psd/psb, avif/heic/heif, exr, hdr, qoi, dds, pnm,\n"
"ico/cur, pcx, xbm/xpm and svg. Unknown formats fall back to ffprobe\n"
"(FFmpeg) when it is found next to this program or on PATH.\n"
"\n"
"Exit code: 0 = all files OK, 1 = some files failed, 2 = usage error.\n";
}

struct Options {
    bool pretty = true;
    bool recursive = false;
    bool useStdin = false;
    bool noFfprobe = false;
    std::string ffprobePath;
    std::string outputPath;
    std::vector<std::string> inputs;
};

static ImageInfo probeOne(const std::string& file, const std::string& ffprobe) {
    ImageInfo m;
    m.file = file;
    m.fileName = pathToUtf8(pathFromUtf8(file).filename());
    m.format = extensionOf(file);

    std::error_code ec;
    fs::path p = pathFromUtf8(file);
    if (!fs::exists(p, ec)) {
        m.error = "file not found";
        return m;
    }
    if (fs::is_directory(p, ec)) {
        m.error = "is a directory";
        return m;
    }
    if (auto sz = fs::file_size(p, ec); !ec)
        m.sizeBytes = static_cast<long long>(sz);

    std::string err;
    if (probeBuiltin(m, err)) return m;

    if (!ffprobe.empty()) {
        ImageInfo fallback = m;
        fallback.details.clear();
        std::string ffErr;
        if (probeWithFfprobe(ffprobe, fallback, ffErr)) return fallback;
        if (!ffErr.empty()) err = ffErr;
    }
    m.error = err;
    return m;
}

static int run(const Options& opt, const std::string& argv0) {
    std::vector<std::string> inputs = opt.inputs;
    if (opt.useStdin) {
        std::string line;
        while (std::getline(std::cin, line)) {
            line = trim(line);
            if (!line.empty()) inputs.push_back(line);
        }
    }
    if (inputs.empty()) {
        printUsage(std::cerr);
        return 2;
    }

    std::string ffprobe;
    if (!opt.noFfprobe) {
        ffprobe = findFfprobe(opt.ffprobePath, argv0);
        if (!opt.ffprobePath.empty() && ffprobe.empty()) {
            std::cerr << "warning: ffprobe not found at \"" << opt.ffprobePath
                      << "\", using built-in parsers only\n";
        }
    }

    std::vector<ImageInfo> results;
    bool anyError = false;
    for (const auto& input : inputs) {
        ExpandResult ex = expandArg(input, opt.recursive);
        if (!ex.error.empty()) {
            ImageInfo m;
            m.file = input;
            m.error = ex.error;
            results.push_back(m);
            anyError = true;
            continue;
        }
        for (const auto& file : ex.files) {
            ImageInfo m = probeOne(file, ffprobe);
            if (!m.ok()) anyError = true;
            results.push_back(m);
        }
    }

    std::string json = toJson(results, opt.pretty);
    if (!opt.outputPath.empty()) {
        const fs::path outputPath = pathFromUtf8(opt.outputPath);
        for (const auto& result : results) {
            std::error_code ec;
            if (fs::equivalent(outputPath, pathFromUtf8(result.file), ec)) {
                std::cerr << "error: output would overwrite input \"" << result.file << "\"\n";
                return 2;
            }
        }
        std::ofstream out(outputPath, std::ios::binary);
        if (!out) {
            std::cerr << "error: cannot write to \"" << opt.outputPath << "\"\n";
            return 2;
        }
        out << json;
        if (!opt.pretty) out << "\n";
        out.close();
        if (!out) {
            std::cerr << "error: cannot finish writing to \"" << opt.outputPath << "\"\n";
            return 2;
        }
    } else {
        std::cout << json;
        if (!opt.pretty) std::cout << "\n";
    }
    return anyError ? 1 : 0;
}

static bool parseArgs(const std::vector<std::string>& args, Options& opt) {
    bool noMoreOptions = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (noMoreOptions || a.empty() || a[0] != '-' || a == "-") {
            opt.inputs.push_back(a);
        } else if (a == "--") {
            noMoreOptions = true;
        } else if (a == "-h" || a == "--help" || a == "/?") {
            printUsage(std::cout);
            std::exit(0);
        } else if (a == "--version") {
            std::cout << "ImgSpec " << kVersion << "\n";
            std::exit(0);
        } else if (a == "-r" || a == "--recursive") {
            opt.recursive = true;
        } else if (a == "--compact") {
            opt.pretty = false;
        } else if (a == "--pretty") {
            opt.pretty = true;
        } else if (a == "--stdin") {
            opt.useStdin = true;
        } else if (a == "--no-ffprobe") {
            opt.noFfprobe = true;
        } else if (a == "-o" || a == "--output") {
            if (++i >= args.size()) {
                std::cerr << "error: " << a << " needs a file name\n";
                return false;
            }
            opt.outputPath = args[i];
        } else if (a == "--ffprobe") {
            if (++i >= args.size()) {
                std::cerr << "error: --ffprobe needs a path\n";
                return false;
            }
            opt.ffprobePath = args[i];
        } else if (a.rfind("--output=", 0) == 0) {
            opt.outputPath = a.substr(9);
        } else if (a.rfind("--ffprobe=", 0) == 0) {
            opt.ffprobePath = a.substr(10);
        } else {
            std::cerr << "error: unknown option: " << a << "\n";
            return false;
        }
    }
    return true;
}

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(wideToUtf8(argv[i]));
    Options opt;
    if (!parseArgs(args, opt)) return 2;
    return run(opt, argc > 0 ? wideToUtf8(argv[0]) : "");
}
#else
int main(int argc, char* argv[]) {
    std::vector<std::string> args(argv + 1, argv + argc);
    Options opt;
    if (!parseArgs(args, opt)) return 2;
    return run(opt, argc > 0 ? argv[0] : "");
}
#endif
