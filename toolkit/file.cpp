// forge file: what a file is by its bytes, not its name: executable and archive formats by their
// magic bytes, and text by encoding, byte-order mark and line endings (NEXT.md item 44).
#include "forge.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef FORGE_TESTS
#include <cstdio>
#include <ctime>
#endif

using namespace std::literals;

namespace {

constexpr std::string_view fileHelp =
    "usage: forge file [--text] [--no-ignore] <path>...\n"
    "\n"
    "Say what each file is from its bytes, not its name. A directory is walked like\n"
    "    forge grep: every .gitignore from the repository top down is honoured, .git\n"
    "    and links are skipped.\n"
    "\n"
    "  --text        one line per file, \"<path>: <type>, <details>\", instead of\n"
    "                compact JSON\n"
    "  --no-ignore   do not read .gitignore files (.git is always skipped)\n"
    "  -h, --help    show this help\n"
    "\n"
    "Formats, from the first 4096 bytes (a PE header that starts later is read\n"
    "    where it is):\n"
    "  pe            machine, kind (library when IMAGE_FILE_DLL is set, else\n"
    "                executable), bits\n"
    "  elf           machine, kind (e_type: relocatable, executable, shared, core;\n"
    "                shared also covers PIE executables), bits, endian\n"
    "  macho         machine, kind (filetype: object, executable, dylib, bundle,\n"
    "                ...), bits, endian; kind universal for a fat binary\n"
    "  mz            an MZ executable without a PE header\n"
    "  zip tar gzip zstd xz bzip2 7z png jpeg gif pdf sqlite wasm\n"
    "A machine or kind code forge does not name is shown as its hex value, \"0x00f3\".\n"
    "\n"
    "Anything else is read whole, in 1 MiB pieces, and is:\n"
    "  empty         no bytes\n"
    "  text          starts with a UTF-16 byte-order mark (FF FE or FE FF), or\n"
    "                holds no NUL byte\n"
    "  binary        holds a NUL byte anywhere and starts with no UTF-16\n"
    "                byte-order mark\n"
    "Text reports:\n"
    "  encoding      ascii (no byte above 0x7F), utf-8, utf-16le, utf-16be (by\n"
    "                byte-order mark only), or invalid-utf-8 / invalid-utf-16 with\n"
    "                invalidOffset, the 0-based byte offset of the first byte that\n"
    "                does not decode (UTF-16: an unpaired surrogate, or an odd\n"
    "                final byte). UTF-32 is not recognised.\n"
    "  bom           whether the file starts with its encoding's byte-order mark\n"
    "  lineEndings   lf, crlf, cr (a CR not followed by LF), mixed (more than one\n"
    "                kind) or none, with the count of each in lf, crlf and cr\n"
    "  finalNewline  whether the file ends with a line ending\n"
    "\n"
    "stdout: {\"files\":[{\"path\":...,\"type\":...,\"size\":...,...}]}.\n"
    "stderr: each path that could not be read.\n"
    "Exit 0 when every path was read, 2 on bad arguments or when any could not be\n"
    "read.\n";

// Bytes read for magic numbers: tar's "ustar" sits at offset 257, and the PE header nearly always
// starts within the first page.
constexpr std::size_t headBytes = 4096;
// Piece size for reading text: large enough that per-read overhead is negligible, small enough to
// stay in cache-sized memory for any file size.
constexpr std::size_t pieceBytes = 1u << 20;
// e_lfanew beyond this is not followed: a real PE header is within the first few hundred bytes.
constexpr std::uint32_t maxPeHeaderOffset = 1u << 24;

// A fixed signature at a fixed offset.
struct Magic {
    std::string_view type;
    std::size_t offset;
    std::string_view bytes;
};

constexpr Magic magics[] = {
    { "zip", 0, "PK\x03\x04"sv },
    { "zip", 0, "PK\x05\x06"sv }, // an empty archive
    { "tar", 257, "ustar"sv },
    { "gzip", 0, "\x1F\x8B\x08"sv }, // method 8 (deflate), the only one defined
    { "zstd", 0, "\x28\xB5\x2F\xFD"sv },
    { "xz", 0, "\xFD"
               "7zXZ\0"sv },
    { "7z", 0, "7z\xBC\xAF\x27\x1C"sv },
    { "png", 0, "\x89PNG\r\n\x1A\n"sv },
    { "jpeg", 0, "\xFF\xD8\xFF"sv },
    { "gif", 0, "GIF87a"sv },
    { "gif", 0, "GIF89a"sv },
    { "pdf", 0, "%PDF-"sv },
    { "sqlite", 0, "SQLite format 3\0"sv },
    { "wasm", 0, "\0asm"sv },
};

// Whether head starts a bzip2 stream: "BZh", a block size digit, then the first block's magic (the
// BCD digits of pi) or the end-of-stream magic (sqrt(pi)) of an empty stream. The six bytes after
// the digit keep a text file that starts "BZh9" from matching.
bool isBzip2(std::string_view head)
{
    return head.size() >= 10 && head.starts_with("BZh") && head[3] >= '1' && head[3] <= '9' &&
           (head.substr(4, 6) == "\x31\x41\x59\x26\x53\x59"sv || head.substr(4, 6) == "\x17\x72\x45\x38\x50\x90"sv);
}

// What forge file reports for one file.
struct FileReport {
    std::string path;
    std::string type;
    std::uint64_t size = 0;
    std::optional<BinaryHeader> binary; // pe, elf, macho
    // text only:
    std::string encoding;
    std::optional<std::uint64_t> invalidOffset;
    bool bom = false;
    LineEndingCounts endings;
    bool finalNewline = false;
};

// How a text scan decodes: by the byte-order mark at the start, else as UTF-8.
enum class Decoding {
    utf8,
    utf16le,
    utf16be
};

// The text half of forge file: fed a file in pieces, finds NUL bytes, bytes above 0x7F, the first
// byte that does not decode, line endings, and the final character.
class TextScan
{
public:
    explicit TextScan(Decoding decoding) : decoding_(decoding) {}

    // Scans the next piece. piece: the file's next bytes.
    void add(std::string_view piece)
    {
        if (piece.empty())
            return;
        if (decoding_ == Decoding::utf8)
            addUtf8(piece);
        else
            addUtf16(piece);
    }

    // Ends the file and fills report's text fields (encoding, invalidOffset, bom, endings,
    // finalNewline).
    void finish(FileReport& report)
    {
        if (decoding_ == Decoding::utf8) {
            if (!invalid_ && !carry_.empty())
                invalid_ = consumed_ + firstInvalidUtf8Offset(carry_).value_or(0); // a sequence cut short by the end
            report.encoding = invalid_ ? "invalid-utf-8" : sawHigh_ ? "utf-8"
                                                                    : "ascii";
            report.bom = bom_;
        } else {
            if (!invalid_ && (!carry_.empty() || highSurrogateAt_))
                invalid_ = highSurrogateAt_ ? *highSurrogateAt_ : consumed_;
            report.encoding = invalid_ ? "invalid-utf-16" : decoding_ == Decoding::utf16le ? "utf-16le"
                                                                                           : "utf-16be";
            report.bom = true;
        }
        endings_.finish();
        report.invalidOffset = invalid_;
        report.endings = endings_;
        report.finalNewline = lastUnit_ == '\n' || lastUnit_ == '\r';
    }

    bool sawNul() const { return sawNul_; }

private:
    Decoding decoding_;
    LineEndingCounts endings_;
    std::string carry_;     // bytes held back from the last piece: the start of a UTF-8 sequence, or an odd UTF-16 byte
    std::uint64_t consumed_ = 0; // file offset of carry_'s first byte
    std::optional<std::uint64_t> invalid_;
    std::optional<std::uint64_t> highSurrogateAt_; // a UTF-16 high surrogate still waiting for its low half
    bool sawNul_ = false;
    bool sawHigh_ = false;
    bool bom_ = false;
    bool started_ = false;
    std::uint32_t lastUnit_ = 0;

    // The length of the prefix of bytes that holds only whole UTF-8 sequences: a lead byte in the
    // last three bytes whose sequence runs past the end is held back for the next piece.
    static std::size_t wholeSequences(std::string_view bytes)
    {
        std::size_t n = bytes.size();
        for (std::size_t k = 1; k <= std::min<std::size_t>(3, n); ++k) {
            auto b = static_cast<unsigned char>(bytes[n - k]);
            if ((b & 0xC0) == 0x80)
                continue;
            std::size_t length = b >= 0xF0 ? 4 : b >= 0xE0 ? 3
                                             : b >= 0xC0   ? 2
                                                           : 1;
            return length > k ? n - k : n;
        }
        return n;
    }

    void addUtf8(std::string_view piece)
    {
        if (!started_)
            bom_ = piece.starts_with("\xEF\xBB\xBF");
        started_ = true;
        sawNul_ = sawNul_ || std::memchr(piece.data(), 0, piece.size()) != nullptr;
        sawHigh_ = sawHigh_ || std::any_of(piece.begin(), piece.end(), [](char c) { return static_cast<unsigned char>(c) > 0x7F; });
        endings_.add(piece);
        lastUnit_ = static_cast<unsigned char>(piece.back());
        if (invalid_)
            return;
        std::string joined;
        std::string_view bytes = piece;
        if (!carry_.empty()) {
            joined = carry_ + std::string(piece);
            bytes = joined;
        }
        std::size_t whole = wholeSequences(bytes);
        if (auto bad = firstInvalidUtf8Offset(bytes.substr(0, whole))) {
            invalid_ = consumed_ + *bad;
            return;
        }
        consumed_ += whole;
        carry_ = std::string(bytes.substr(whole));
    }

    void addUtf16(std::string_view piece)
    {
        std::string bytes = carry_ + std::string(piece);
        std::size_t begin = 0;
        if (!started_)
            begin = 2; // the byte-order mark
        started_ = true;
        std::string narrowed; // one char per code unit: itself when ASCII, else 'x', for the line ending count
        narrowed.reserve(bytes.size() / 2);
        std::size_t i = begin;
        for (; i + 1 < bytes.size(); i += 2) {
            auto first = static_cast<unsigned char>(bytes[i]);
            auto second = static_cast<unsigned char>(bytes[i + 1]);
            std::uint32_t unit = decoding_ == Decoding::utf16le ? (second << 8 | first) : (first << 8 | second);
            std::uint64_t at = consumed_ + i;
            if (!invalid_) {
                bool high = unit >= 0xD800 && unit <= 0xDBFF;
                bool low = unit >= 0xDC00 && unit <= 0xDFFF;
                if (highSurrogateAt_ && !low)
                    invalid_ = *highSurrogateAt_;
                else if (!highSurrogateAt_ && low)
                    invalid_ = at;
                highSurrogateAt_.reset();
                if (high && !invalid_)
                    highSurrogateAt_ = at;
            }
            narrowed += unit < 0x80 ? static_cast<char>(unit) : 'x';
            lastUnit_ = unit;
        }
        endings_.add(narrowed);
        consumed_ += i;
        carry_ = bytes.substr(i);
    }
};

// Opens the file at osPath for reading. osPath: UTF-8.
std::ifstream openFile(const std::string& osPath)
{
    return std::ifstream(pathFromUtf8(osPath), std::ios::binary);
}

// Reads up to count more bytes from in onto the end of into. Returns how many were read.
std::size_t readMore(std::ifstream& in, std::string& into, std::size_t count)
{
    std::size_t old = into.size();
    into.resize(old + count);
    in.read(into.data() + old, static_cast<std::streamsize>(count));
    std::size_t got = static_cast<std::size_t>(in.gcount());
    into.resize(old + got);
    return got;
}

// Classifies the file at osPath, shown as display. Returns the report, or a named error.
std::expected<FileReport, std::string> classify(const std::string& display, const std::string& osPath)
{
    std::ifstream in = openFile(osPath);
    if (!in)
        return std::unexpected("cannot read " + display);
    FileReport report;
    report.path = display;
    std::string head;
    readMore(in, head, headBytes);

    // A PE header past the first read: read on up to it.
    if (head.size() == headBytes && head.starts_with("MZ") && head.size() >= 0x40) {
        std::uint32_t lfanew = 0;
        for (int i = 3; i >= 0; --i)
            lfanew = lfanew << 8 | static_cast<unsigned char>(head[0x3C + static_cast<std::size_t>(i)]);
        if (lfanew < maxPeHeaderOffset && lfanew + 26u > head.size())
            readMore(in, head, lfanew + 26u - head.size());
    }

    auto sizeOnDisk = [&]() -> std::expected<std::uint64_t, std::string> {
        std::error_code ec;
        auto size = std::filesystem::file_size(pathFromUtf8(osPath), ec);
        if (ec)
            return std::unexpected("cannot read " + display + ": " + ec.message());
        return static_cast<std::uint64_t>(size);
    };
    auto known = [&](std::string type) -> std::expected<FileReport, std::string> {
        auto size = sizeOnDisk();
        if (!size)
            return std::unexpected(size.error());
        report.type = std::move(type);
        report.size = *size;
        return report;
    };

    if (auto header = peekBinaryHeader(head)) {
        report.binary = header;
        return known(header->format);
    }
    if (head.starts_with("MZ"))
        return known("mz");
    for (const Magic& m : magics)
        if (head.size() >= m.offset + m.bytes.size() && head.substr(m.offset, m.bytes.size()) == m.bytes)
            return known(std::string(m.type));
    if (isBzip2(head))
        return known("bzip2");

    Decoding decoding = head.starts_with("\xFF\xFE") ? Decoding::utf16le : head.starts_with("\xFE\xFF") ? Decoding::utf16be
                                                                                                        : Decoding::utf8;
    TextScan scan(decoding);
    scan.add(head);
    std::uint64_t size = head.size();
    std::string piece;
    while (in) {
        piece.clear();
        std::size_t got = readMore(in, piece, pieceBytes);
        if (got == 0)
            break;
        scan.add(piece);
        size += got;
    }
    if (in.bad())
        return std::unexpected("cannot read " + display + ": read failed");
    report.size = size;
    if (size == 0)
        report.type = "empty";
    else if (decoding == Decoding::utf8 && scan.sawNul())
        report.type = "binary";
    else {
        report.type = "text";
        scan.finish(report);
    }
    return report;
}

// The line endings a report's counts name: one kind, mixed, or none.
std::string_view lineEndingsName(const LineEndingCounts& e)
{
    int kinds = (e.lf > 0) + (e.crlf > 0) + (e.cr > 0);
    if (kinds == 0)
        return "none";
    if (kinds > 1)
        return "mixed";
    return e.lf > 0 ? "lf" : e.crlf > 0 ? "crlf"
                                        : "cr";
}

void writeJson(JsonWriter& w, const FileReport& r)
{
    w.beginObject().key("path").string(sanitizeUtf8(r.path)).key("type").string(r.type).key("size").integer(r.size);
    if (r.binary) {
        if (!r.binary->machine.empty())
            w.key("machine").string(r.binary->machine);
        w.key("kind").string(r.binary->kind);
        if (r.binary->bits != 0)
            w.key("bits").integer(r.binary->bits);
        if (r.binary->format != "pe")
            w.key("endian").string(r.binary->bigEndian ? "big" : "little");
    }
    if (r.type == "text") {
        w.key("encoding").string(r.encoding);
        if (r.invalidOffset)
            w.key("invalidOffset").integer(*r.invalidOffset);
        w.key("bom").boolean(r.bom).key("lineEndings").string(lineEndingsName(r.endings));
        w.key("lf").integer(r.endings.lf).key("crlf").integer(r.endings.crlf).key("cr").integer(r.endings.cr);
        w.key("finalNewline").boolean(r.finalNewline);
    }
    w.endObject();
}

std::string textLine(const FileReport& r)
{
    std::string line = r.path + ": " + r.type;
    if (r.binary) {
        if (!r.binary->machine.empty())
            line += ", " + r.binary->machine;
        line += ", " + r.binary->kind;
        if (r.binary->bits != 0)
            line += ", " + std::to_string(r.binary->bits) + "-bit";
        if (r.binary->format != "pe")
            line += r.binary->bigEndian ? ", big-endian" : ", little-endian";
    }
    if (r.type == "text") {
        line += ", " + r.encoding;
        if (r.invalidOffset)
            line += " at byte " + std::to_string(*r.invalidOffset);
        if (r.bom)
            line += ", bom";
        std::string_view endings = lineEndingsName(r.endings);
        line += ", " + std::string(endings);
        if (endings == "mixed")
            line += " (lf " + std::to_string(r.endings.lf) + ", crlf " + std::to_string(r.endings.crlf) + ", cr " +
                    std::to_string(r.endings.cr) + ")";
        else if (endings != "none")
            line += " (" + std::to_string(r.endings.lf + r.endings.crlf + r.endings.cr) + ")";
        line += r.finalNewline ? ", final newline" : ", no final newline";
    }
    return line + "\n";
}

} // namespace

int fileCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    bool text = false;
    bool useIgnore = true;
    std::vector<std::string> paths;
    for (std::string_view arg : args) {
        if (arg == "-h" || arg == "--help") {
            sayHelp(out, fileHelp);
            return 0;
        }
        if (arg == "--text")
            text = true;
        else if (arg == "--no-ignore")
            useIgnore = false;
        else if (arg.starts_with("-") && arg != "-") {
            say(err, "forge file: unknown option '" + std::string(arg) + "' (see forge file --help)\n");
            return 2;
        } else
            paths.emplace_back(arg);
    }
    if (paths.empty()) {
        say(err, "forge file: no path given (see forge file --help)\n");
        return 2;
    }
    auto walked = walkPaths(paths, useIgnore, std::min(16u, std::max(1u, std::thread::hardware_concurrency())));
    if (!walked) {
        say(err, "forge file: " + walked.error() + "\n");
        return 2;
    }
    int status = walked->accessDenied > 0 ? 2 : 0;
    if (walked->accessDenied > 0)
        say(err, "forge file: " + std::to_string(walked->accessDenied) + " paths could not be read\n");
    JsonWriter w;
    w.beginObject().key("files").beginArray();
    std::string lines;
    for (const WalkedFile& f : walked->files) {
        auto report = classify(f.display, f.osPath);
        if (!report) {
            say(err, "forge file: " + report.error() + "\n");
            status = 2;
            continue;
        }
        if (text)
            lines += textLine(*report);
        else
            writeJson(w, *report);
    }
    w.endArray().endObject();
    say(out, text ? lines : w.text() + "\n");
    return status;
}

#ifdef FORGE_TESTS
namespace {

struct FileSinkBuffer {
    std::string text;
    static void write(void* context, std::string_view value) { static_cast<FileSinkBuffer*>(context)->text += value; }
    Sink sink() { return Sink{ this, &FileSinkBuffer::write }; }
};

struct FileRun {
    int code;
    std::string out;
    std::string err;
};

FileRun runFile(std::vector<std::string_view> args)
{
    FileSinkBuffer out;
    FileSinkBuffer err;
    int code = fileCommand(args, out.sink(), err.sink());
    return { code, out.text, err.text };
}

void writeBytes(const std::filesystem::path& path, std::string_view bytes)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

int runFileTests()
{
    namespace fs = std::filesystem;
    int failures = 0;
    auto check = [&](bool ok, const char* expr, int line) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "file test failed at line %d: %s\n", line, expr);
        }
    };
#define CHECK_FILE(expr) check(static_cast<bool>(expr), #expr, __LINE__)

    fs::path dir = fs::temp_directory_path() / ("forge-file-test-" + std::to_string(std::hash<std::string>{}(__FILE__) ^
                                                                                    static_cast<std::size_t>(std::time(nullptr))));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    auto put = [&](std::string_view name, std::string_view bytes) {
        writeBytes(dir / name, bytes);
        return pathToUtf8(dir / name);
    };
    // The --text line for bytes written to a fresh file, without its "<path>: " prefix.
    auto describe = [&](std::string_view bytes) {
        std::string path = put("probe", bytes);
        FileRun r = runFile({ "--text", path });
        std::string line = r.out;
        if (line.starts_with(path + ": "))
            line.erase(0, path.size() + 2);
        if (r.code != 0)
            line = "exit " + std::to_string(r.code) + ": " + r.err;
        return line;
    };

    // Line endings: each kind, mixed counts, a CRLF never counted as CR + LF, and final newline.
    CHECK_FILE(describe("a\nb\n") == "text, ascii, lf (2), final newline\n");
    CHECK_FILE(describe("a\r\nb\r\n") == "text, ascii, crlf (2), final newline\n");
    CHECK_FILE(describe("a\rb\r") == "text, ascii, cr (2), final newline\n");
    CHECK_FILE(describe("a\nb\r\nc\rd") == "text, ascii, mixed (lf 1, crlf 1, cr 1), no final newline\n");
    CHECK_FILE(describe("no newline") == "text, ascii, none, no final newline\n");
    CHECK_FILE(describe("") == "empty\n");

    // Encodings: UTF-8 with and without a BOM, invalid UTF-8 at its first bad byte, UTF-16 both
    // ways.
    CHECK_FILE(describe("caf\xC3\xA9\n") == "text, utf-8, lf (1), final newline\n");
    CHECK_FILE(describe("\xEF\xBB\xBFx\r\n") == "text, utf-8, bom, crlf (1), final newline\n");
    CHECK_FILE(describe("ok\ncaf\xE9\n") == "text, invalid-utf-8 at byte 6, lf (2), final newline\n");
    CHECK_FILE(describe("ab\xE2\x82") == "text, invalid-utf-8 at byte 2, none, no final newline\n");
    CHECK_FILE(describe("\xFF\xFE"
                        "a\0\r\0\n\0"sv) == "text, utf-16le, bom, crlf (1), final newline\n");
    CHECK_FILE(describe("\xFE\xFF\0a\0\n\0b"sv) == "text, utf-16be, bom, lf (1), no final newline\n");
    CHECK_FILE(describe("\xFF\xFE"
                        "a\0\x00\xDC"sv) == "text, invalid-utf-16 at byte 4, bom, none, no final newline\n");
    CHECK_FILE(describe("\xFF\xFE\x3D\xD8\x00\xDE"sv) == "text, utf-16le, bom, none, no final newline\n"); // a surrogate pair

    // Binary vs. text: one NUL anywhere makes a file binary, however late.
    CHECK_FILE(describe(std::string(100000, 'a') + '\0') == "binary\n");

    // A UTF-8 sequence and a CRLF split where the second 1 MiB piece starts are still one sequence
    // and one CRLF; a bad byte after a held-back lead byte is found at the lead byte's file offset.
    {
        std::string bytes(headBytes + pieceBytes - 1, 'a');
        bytes[10] = '\n';
        CHECK_FILE(describe(bytes + "\xC3\xA9") == "text, utf-8, lf (1), no final newline\n");
        CHECK_FILE(describe(bytes + "\xE2(z") ==
                   "text, invalid-utf-8 at byte " + std::to_string(bytes.size()) + ", lf (1), no final newline\n");
        CHECK_FILE(describe(bytes + "\xE2") ==
                   "text, invalid-utf-8 at byte " + std::to_string(bytes.size()) + ", lf (1), no final newline\n");
        bytes[0] = '\r';
        CHECK_FILE(describe(bytes + "\r\nz") == "text, ascii, mixed (lf 1, crlf 1, cr 1), no final newline\n");
    }

    // Magic bytes, including tar's at offset 257 and bzip2's block magic.
    std::string tar(512, '\0');
    tar.replace(257, 5, "ustar");
    CHECK_FILE(describe(tar) == "tar\n");
    CHECK_FILE(describe("PK\x03\x04rest"sv) == "zip\n");
    CHECK_FILE(describe("\x89PNG\r\n\x1A\n...."sv) == "png\n");
    CHECK_FILE(describe("%PDF-1.7\n") == "pdf\n");
    CHECK_FILE(describe("SQLite format 3\0...."sv) == "sqlite\n");
    CHECK_FILE(describe("\0asm\x01\0\0\0"sv) == "wasm\n");
    CHECK_FILE(describe("\xFD"
                        "7zXZ\0\0"sv) == "xz\n");
    CHECK_FILE(describe("BZh91AY&SY...."sv) == "bzip2\n");
    CHECK_FILE(describe("BZh9 is text\n") == "text, ascii, lf (1), final newline\n");
    CHECK_FILE(describe("MZ-not-a-pe") == "mz\n");
    // Mach-O 64-bit little-endian arm64 dylib, and a big-endian 32-bit x86 executable.
    CHECK_FILE(describe("\xCF\xFA\xED\xFE\x0C\0\0\x01\0\0\0\0\x06\0\0\0"sv) == "macho, aarch64, dylib, 64-bit, little-endian\n");
    CHECK_FILE(describe("\xFE\xED\xFA\xCE\0\0\0\x07\0\0\0\0\0\0\0\x02"sv) == "macho, x86, executable, 32-bit, big-endian\n");
    // A big-endian ELF32 (PowerPC) reads its fields big-endian; an unnamed machine shows as hex.
    {
        std::string elf = "\x7F"
                          "ELF\x01\x02\x01"s +
                          std::string(9, '\0') + "\0\x02\0\x14"s;
        CHECK_FILE(describe(elf) == "elf, ppc, executable, 32-bit, big-endian\n");
        elf[19] = '\x77';
        CHECK_FILE(describe(elf) == "elf, 0x0077, executable, 32-bit, big-endian\n");
    }

    // Real PE and ELF fixtures.
    std::string fixtures = fixturesDirectory();
    {
        FileRun r = runFile({ "--text", fixtures + "peX64/main.dll", fixtures + "peArm64/main.dll", fixtures + "elfX64/libfixture.so",
                              fixtures + "elfArm64/executable", fixtures + "elfStatic/executable" });
        CHECK_FILE(r.code == 0);
        CHECK_FILE(r.out.find("peX64/main.dll: pe, x86-64, library, 64-bit\n") != std::string::npos);
        CHECK_FILE(r.out.find("peArm64/main.dll: pe, aarch64, library, 64-bit\n") != std::string::npos);
        CHECK_FILE(r.out.find("elfX64/libfixture.so: elf, x86-64, shared, 64-bit, little-endian\n") != std::string::npos);
        CHECK_FILE(r.out.find("elfArm64/executable: elf, aarch64, shared, 64-bit, little-endian\n") != std::string::npos);
        CHECK_FILE(r.out.find("elfStatic/executable: elf, x86-64, executable, 64-bit, little-endian\n") != std::string::npos);
    }

    // JSON: one object per file in path order, with the text fields, through a directory walk that
    // honours .gitignore; then the failures: an unreadable path and an unknown option.
    {
        fs::path tree = dir / "tree";
        fs::create_directories(tree / "sub", ec);
        fs::create_directories(tree / ".git", ec); // makes tree a repository top, so its .gitignore counts
        writeBytes(tree / ".gitignore", "skip.txt\n");
        writeBytes(tree / "skip.txt", "x\n");
        writeBytes(tree / "sub" / "b.txt", "\xC3\xA9\r\n");
        FileRun r = runFile({ pathToUtf8(tree) });
        std::string prefix = pathToUtf8(tree) + "/";
        CHECK_FILE(r.code == 0);
        CHECK_FILE(r.out == "{\"files\":[{\"path\":\"" + prefix + ".gitignore\",\"type\":\"text\",\"size\":9,\"encoding\":\"ascii\","
                                                                  "\"bom\":false,\"lineEndings\":\"lf\",\"lf\":1,\"crlf\":0,\"cr\":0,\"finalNewline\":true},"
                                                                  "{\"path\":\"" +
                                prefix + "sub/b.txt\",\"type\":\"text\",\"size\":4,\"encoding\":\"utf-8\","
                                         "\"bom\":false,\"lineEndings\":\"crlf\",\"lf\":0,\"crlf\":1,\"cr\":0,\"finalNewline\":true}]}\n");
        CHECK_FILE(runFile({ "--no-ignore", pathToUtf8(tree) }).out.find("skip.txt") != std::string::npos);
        FileRun missing = runFile({ pathToUtf8(dir / "missing") });
        CHECK_FILE(missing.code == 2 && missing.err.find("path not found") != std::string::npos);
        CHECK_FILE(runFile({ "--bogus", "x" }).code == 2);
        CHECK_FILE(runFile({}).code == 2);
        CHECK_FILE(runFile({ "--help" }).out.starts_with("usage: forge file"));
    }

    fs::remove_all(dir, ec);
#undef CHECK_FILE
    return failures;
}
#endif
