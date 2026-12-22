/* ISO 9660 and PlayStation serial parsing extracted from __ignore_archive/src/UPS_SID.cpp. */
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" {
#include "iomanX_port.h"
}
static constexpr std::string_view PS_PREFIXES[] = {
    // PAL (Europe)
    "SCES", "SCED", "SLES", "SLED", "PEPX",
    // NTSC-U/C (USA / Canada)
    "SCUS", "SCUD", "SLUS", "SLUD", "SKUS",
    "PAPX", "PBPX", "PCPX", "PDPX", "PUPX", "PSXC",
    // NTSC-J (Japon)
    "SCPS", "SCPM", "SCPN", "SCPD",
    "SLPS", "SLPM", "SLPD",
    "SIPS", "SRPM", "LDTL", "PTRM",
    // NTSC-A (Asie)
    "SCAJ", "SLAJ",
    // NTSC-K (Coree)
    "SCKA", "SLKA",
    // NTSC-C (Chine)
    "SCCS",
    // Promos / compilations (region variable)
    "PTPX", "PSRM", "ESPM"
};

// Hash 4-octets -> bool, pour lookup O(1) par position.
static const std::unordered_set<uint32_t>& prefix_hashes() {
    static const std::unordered_set<uint32_t> s = []() {
        std::unordered_set<uint32_t> r;
        for (auto& p : PS_PREFIXES) {
            uint32_t h = (uint32_t(uint8_t(p[0])) << 24)
                       | (uint32_t(uint8_t(p[1])) << 16)
                       | (uint32_t(uint8_t(p[2])) << 8)
                       |  uint32_t(uint8_t(p[3]));
            r.insert(h);
        }
        return r;
    }();
    return s;
}

// Bitmap "ce byte peut-il etre le debut d'un prefixe ?". Permet de skipper
// rapidement 98%+ des positions en une seule instruction.
static const std::array<bool, 256>& prefix_start_byte() {
    static const std::array<bool, 256> a = []() {
        std::array<bool, 256> b{};
        for (auto& p : PS_PREFIXES) b[static_cast<uint8_t>(p[0])] = true;
        b[static_cast<uint8_t>('L')] = true; // pour LSP
        return b;
    }();
    return a;
}

static bool g_debug = false;
static std::string to_upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

static size_t match_id_len(const char* d, size_t avail) {
    if (avail < 9) return 0;
    size_t i = 4;
    if (d[i] == '_' || d[i] == '-') {
        ++i;
        if (i + 5 > avail) return 0;
    }
    for (int k = 0; k < 3; ++k) {
        unsigned char c = static_cast<unsigned char>(d[i + k]);
        if (c < '0' || c > '9') return 0;
    }
    i += 3;
    if (i < avail && d[i] == '.') ++i;
    if (i + 2 > avail) return 0;
    for (int k = 0; k < 2; ++k) {
        unsigned char c = static_cast<unsigned char>(d[i + k]);
        if (c < '0' || c > '9') return 0;
    }
    i += 2;
    // Garde : pas de chiffre colle (evite "SLES001234" matche en "SLES00123")
    if (i < avail) {
        unsigned char c = static_cast<unsigned char>(d[i]);
        if (c >= '0' && c <= '9') return 0;
    }
    return i;
}

// Format LSP strict : LSP[0-9]{5}.[0-9]{3}
static size_t match_lsp_len(const char* d, size_t avail) {
    if (avail < 12) return 0;
    if (d[0] != 'L' || d[1] != 'S' || d[2] != 'P') return 0;
    for (int k = 3; k < 8; ++k) {
        unsigned char c = static_cast<unsigned char>(d[k]);
        if (c < '0' || c > '9') return 0;
    }
    if (d[8] != '.') return 0;
    for (int k = 9; k < 12; ++k) {
        unsigned char c = static_cast<unsigned char>(d[k]);
        if (c < '0' || c > '9') return 0;
    }
    if (avail > 12) {
        unsigned char c = static_cast<unsigned char>(d[12]);
        if (c >= '0' && c <= '9') return 0;
    }
    return 12;
}

// Cherche le premier ID dans un buffer. Retourne la sous-chaine matchee
// ou "". O(N) avec constante tres faible grace au fast-skip sur le byte
// de depart.
static std::string find_id_in_buffer(const char* data, size_t len) {
    if (len < 9) return {};
    const auto& starts = prefix_start_byte();
    const auto& hashes = prefix_hashes();
    for (size_t i = 0; i + 9 <= len; ++i) {
        if (!starts[static_cast<uint8_t>(data[i])]) continue;
        // Prefixes 4 lettres
        if (i + 4 <= len) {
            uint32_t h = (uint32_t(uint8_t(data[i]))     << 24)
                       | (uint32_t(uint8_t(data[i + 1])) << 16)
                       | (uint32_t(uint8_t(data[i + 2])) << 8)
                       |  uint32_t(uint8_t(data[i + 3]));
            if (hashes.count(h)) {
                size_t mlen = match_id_len(data + i, len - i);
                if (mlen > 0) return std::string(data + i, mlen);
            }
        }
        // LSP strict
        if (data[i] == 'L' && i + 12 <= len
            && data[i + 1] == 'S' && data[i + 2] == 'P') {
            size_t mlen = match_lsp_len(data + i, len - i);
            if (mlen > 0) return std::string(data + i, mlen);
        }
    }
    return {};
}

// Normalise un ID brut vers le format canonique "SLES_000.49".
// Accepte SLES_000.49, SLES-000.49, SLES_00049, SLES-00049, SLES00049.
// Preserve LSP00000.000 inchange.
static std::string normalize_id(const std::string& raw) {
    if (raw.empty()) return raw;
    if (raw.size() >= 3 && raw.substr(0, 3) == "LSP"
        && raw.find('.') != std::string::npos)
        return raw;
    std::string digits, prefix;
    for (char c : raw) {
        if (std::isalpha(static_cast<unsigned char>(c))) prefix += c;
        else if (std::isdigit(static_cast<unsigned char>(c))) digits += c;
    }
    if (prefix.size() != 4 || digits.size() != 5) return raw;
    return prefix + "_" + digits.substr(0, 3) + "." + digits.substr(3);
}

struct Iso9660 {
    uint32_t sector_size;  // 2048 ou 2352
    uint32_t user_offset;  // 0, 16 ou 24
    uint32_t root_lba;
    uint32_t root_size;    // octets
    uint32_t volume_space_size = 0;  // PVD offset 80, nb total de secteurs 2048o
    std::string volume_label;  // PVD offset 40, 32 octets (trim espaces)
};

// Classifie un PS2/PS1 game comme CD ou DVD d'apres volume_space_size
// (cf. hdl-dump : CD-ROM max ~703 MB, tout le reste est DVD).
// Retourne "CD", "DVD" ou "?" si inconnu.
static const char* classify_media(uint32_t volume_space_size) {
    if (volume_space_size == 0) return "?";
    // Seuil : 360000 secteurs (~703 MB) = capacite max d'un CD 80 min
    // Au-dela, c'est forcement un DVD-ROM.
    return (volume_space_size <= 360000u) ? "CD" : "DVD";
}
struct IsoSource {
    virtual ~IsoSource() = default;
    virtual bool read_raw(uint64_t offset, char* out, size_t len) = 0;
};

static bool read_user_data(IsoSource& src, const Iso9660& iso,
                           uint32_t lba, char* out, size_t n) {
    if (n > 2048) n = 2048;
    uint64_t pos = uint64_t(lba) * iso.sector_size + iso.user_offset;
    return src.read_raw(pos, out, n);
}

// Lit total octets en couvrant plusieurs secteurs consecutifs si besoin.
static bool read_multi_sector(IsoSource& src, const Iso9660& iso,
                              uint32_t start_lba, char* out, size_t total) {
    size_t read = 0;
    uint32_t lba = start_lba;
    while (read < total) {
        size_t n = std::min<size_t>(2048, total - read);
        if (!read_user_data(src, iso, lba, out + read, n)) return false;
        read += n;
        ++lba;
    }
    return true;
}

// Essaie plusieurs formats de secteurs pour detecter l'ISO 9660.
static bool detect_iso_format(IsoSource& src, Iso9660& info, char* descriptor = nullptr) {
    struct Format { uint32_t sector; uint32_t offset; };
    static constexpr Format formats[] = {
        {2048, 0},   // ISO / DVD
        {2352, 24},  // Mode 2 Form 1 (PS1/PS2 CD)
        {2352, 16},  // Mode 1
        {2336, 8},   // Mode 2 without sync and header
    };
    char buf[2048];
    for (auto& fmt : formats) {
        info.sector_size = fmt.sector;
        info.user_offset = fmt.offset;
        if (!read_user_data(src, info, 16, buf, 2048)) continue;
        if (static_cast<uint8_t>(buf[0]) != 1) continue;
        if (std::memcmp(buf + 1, "CD001", 5) != 0) continue;
        if (descriptor) std::memcpy(descriptor, buf, sizeof buf);
        // PVD : root directory record a l'offset 156
        const uint8_t* rdr = reinterpret_cast<const uint8_t*>(buf + 156);
        std::memcpy(&info.root_lba,  rdr + 2,  4);
        std::memcpy(&info.root_size, rdr + 10, 4);
        // PVD : volume identifier a l'offset 40, 32 octets (padding espace)
        {
            std::string lbl(buf + 40, 32);
            while (!lbl.empty() && (lbl.back() == ' ' || lbl.back() == '\0'))
                lbl.pop_back();
            info.volume_label = lbl;
        }
        // PVD : volume_space_size a l'offset 80 (LE uint32, puis BE uint32).
        // On prend le LE. C'est le nombre total de secteurs logiques (2048o)
        // -> permet de distinguer CD (<=~703MB) et DVD, meme sur une image
        // compressee (on ne se fie PAS a la taille du fichier sur disque).
        std::memcpy(&info.volume_space_size, buf + 80, 4);
        if (g_debug) {
            double mb = (double)info.volume_space_size * 2048.0 / (1024.0 * 1024.0);
            std::fprintf(stderr,
                "  [iso9660] format %u/%u, root LBA=%u, root size=%u, label=\"%s\", "
                "vol_sectors=%u (~%.1f MB, %s)\n",
                info.sector_size, info.user_offset,
                info.root_lba, info.root_size,
                info.volume_label.c_str(),
                info.volume_space_size, mb,
                classify_media(info.volume_space_size));
        }
        return true;
    }
    return false;
}

// Parcourt un repertoire ISO 9660 a la recherche de SYSTEM.CNF.
// Retourne LBA + taille du fichier si trouve.
static bool find_system_cnf(IsoSource& src, const Iso9660& iso,
                            uint32_t& out_lba, uint32_t& out_size) {
    if (iso.root_size == 0 || iso.root_size > 10 * 1024 * 1024) return false;
    std::vector<char> dir(iso.root_size);
    if (!read_multi_sector(src, iso, iso.root_lba, dir.data(), iso.root_size))
        return false;

    static constexpr char TARGET[] = "SYSTEM.CNF";
    constexpr size_t TARGET_LEN = sizeof(TARGET) - 1;

    size_t pos = 0;
    while (pos < dir.size()) {
        uint8_t len = static_cast<uint8_t>(dir[pos]);
        if (len == 0) {
            // Fin de records dans ce secteur : saute au debut du suivant
            size_t next = ((pos / 2048) + 1) * 2048;
            if (next >= dir.size()) break;
            pos = next;
            continue;
        }
        if (len < 33 || pos + len > dir.size()) break;
        uint8_t name_len = static_cast<uint8_t>(dir[pos + 32]);
        if (name_len > 0 && pos + 33 + name_len <= dir.size()) {
            // Retire eventuel ";1" de version
            size_t eff_len = name_len;
            for (size_t k = 0; k < name_len; ++k) {
                if (dir[pos + 33 + k] == ';') { eff_len = k; break; }
            }
            if (eff_len == TARGET_LEN) {
                bool match = true;
                for (size_t k = 0; k < TARGET_LEN; ++k) {
                    char c = dir[pos + 33 + k];
                    char uc = static_cast<char>(
                        std::toupper(static_cast<unsigned char>(c)));
                    if (uc != TARGET[k]) { match = false; break; }
                }
                if (match) {
                    std::memcpy(&out_lba,  dir.data() + pos + 2,  4);
                    std::memcpy(&out_size, dir.data() + pos + 10, 4);
                    if (g_debug) {
                        std::fprintf(stderr,
                            "  [iso9660] SYSTEM.CNF trouve : LBA=%u, size=%u\n",
                            out_lba, out_size);
                    }
                    return true;
                }
            }
        }
        pos += len;
    }
    if (g_debug) std::fprintf(stderr, "  [iso9660] SYSTEM.CNF introuvable\n");
    return false;
}

// ------------------------------------------------------------
//  Exceptions PS1 : jeux sans SYSTEM.CNF
// ------------------------------------------------------------
// Certains jeux PS1 n'embarquent pas SYSTEM.CNF. On les identifie soit
// par leur volume label (nom du disque), soit par la presence d'un
// fichier unique dans le root directory.

static const std::unordered_map<std::string, std::string>& ps1_label_map() {
    static const std::unordered_map<std::string, std::string> m = {
        {"MEDAROT_R",        "SLPS_024.14"},
        {"DRAGONWARRIOR7_1", "SLUS_012.06"},
        {"DRAGONWARRIOR7_2", "SLUS_013.46"},
        {"ROAD WRITER",      "907127.001"},
        {"DEJIKURO",         "SLPS_005.49"},
        {"PACHIOKUN",        "SLPS_000.37"},
        {"SLPS_00137",       "SLPS_001.37"},
    };
    return m;
}

// Cles : nom tel qu'il apparait dans le directory record ISO 9660
// (majuscules, avec suffixe de version ";1").
static const std::unordered_map<std::string, std::string>& ps1_file_map() {
    static const std::unordered_map<std::string, std::string> m = {
        {"LADIES.DA;1",     "SLPS_000.23"},
        {"BANNY.VDF;1",     "SLPS_000.04"},
        {"NP_ISHI0.SPL;1",  "SLPS_001.13"},
        {"G9_100L.DA;1",    "SLPS_000.38"},
        {"MYST.CCS;1",      "SLPS_000.24"},
        {"ATLUS.STR;1",     "SLPS_001.04"},
        {"ATKDAT.CFL;1",    "SCPS_100.02"},
        {"RX78.TMD;1",      "SLPS_000.35"},
        {"_HA30.STR;1",     "SCPS_100.16"},
        {"A_LOGO.STR;1",    "SLPS_000.85"},
        {"ENTSTAR.STR;1",   "SLPS_000.22"},
        {"KAMI00.BIN;1",    "SLPS_000.89"},
        {"DEGI3.STR;1",     "SLPS_000.00"},  // placeholder : ID a renseigner
        {"LOG.BAK;1",       "SLPS_000.51"},
        {"WIN_FNT2.BIN;1",  "SLPS_000.90"},
        {"PACHI2BG.TIM;1",  "SLPS_000.21"},
        {"RDATWI.BIN;1",    "SLPS_000.37"},
        {"AH1MAP.MAP;1",    "SLPS_000.60"},
        {"TORNYA.TPC;1",    "SLPS_000.92"},
        {"EPI_MCH.STR;1",   "SCPS_100.09"},
        {"H_TAISOH.VHB;1",  "SLPS_000.00"},  // placeholder : ID a renseigner
        {"OBJ.RRO;1",       "SLPS_000.01"},
        {"VTENNIS.STR;1",   "SLPS_001.03"},
        {"QUE184.TIM;1",    "SLPS_000.07"},
        {"GOACC.TIM;1",     "SLPS_000.48"},
        {"OPENXA.STR;1",    "SLPS_000.65"},
    };
    return m;
}

// Cherche un match d'exception PS1 a partir du volume label ou d'un nom
// de fichier dans le root directory. Retourne "" si aucun match.
static std::string lookup_ps1_exception(IsoSource& src, const Iso9660& iso) {
    // 1. Volume label
    if (!iso.volume_label.empty()) {
        const auto& labels = ps1_label_map();
        auto it = labels.find(iso.volume_label);
        if (it != labels.end()) {
            if (g_debug) std::fprintf(stderr,
                "  [ps1 exception] label \"%s\" -> %s\n",
                iso.volume_label.c_str(), it->second.c_str());
            return it->second;
        }
    }

    // 2. Nom de fichier dans le root directory
    if (iso.root_size == 0 || iso.root_size > 10 * 1024 * 1024) return {};
    std::vector<char> dir(iso.root_size);
    if (!read_multi_sector(src, iso, iso.root_lba, dir.data(), iso.root_size))
        return {};

    const auto& files = ps1_file_map();
    size_t pos = 0;
    while (pos < dir.size()) {
        uint8_t len = static_cast<uint8_t>(dir[pos]);
        if (len == 0) {
            size_t next = ((pos / 2048) + 1) * 2048;
            if (next >= dir.size()) break;
            pos = next;
            continue;
        }
        if (len < 33 || pos + len > dir.size()) break;
        uint8_t name_len = static_cast<uint8_t>(dir[pos + 32]);
        if (name_len > 0 && pos + 33 + name_len <= dir.size()) {
            std::string name(dir.data() + pos + 33, name_len);
            // Les noms sont deja en majuscules dans ISO 9660 Level 1/2
            auto fit = files.find(name);
            if (fit != files.end()) {
                if (g_debug) std::fprintf(stderr,
                    "  [ps1 exception] fichier \"%s\" -> %s\n",
                    name.c_str(), fit->second.c_str());
                return fit->second;
            }
        }
        pos += len;
    }
    return {};
}

namespace {

class PfsImage final : public IsoSource {
public:
    explicit PfsImage(const std::string& path)
        : fd(iomanX_open(path.c_str(), FIO_O_RDONLY)) {}

    ~PfsImage() override {
        if (fd >= 0) iomanX_close(fd);
    }

    PfsImage(const PfsImage&) = delete;
    PfsImage& operator=(const PfsImage&) = delete;

    bool read_raw(uint64_t offset, char* out, size_t len) override {
        if (fd < 0 || offset > INT64_MAX - base) return false;
        const int64_t position = static_cast<int64_t>(base + offset);
        if (iomanX_lseek64(fd, position, FIO_SEEK_SET) != position) return false;
        while (len > 0) {
            const int count = iomanX_read(fd, out, len);
            if (count <= 0) return false;
            out += count;
            len -= count;
        }
        return true;
    }

    int fd;
    uint64_t base = 0;
};

struct CueTrack {
    std::string filename;
    uint64_t offset = 0;
};

bool safe_filename(const std::string& name) {
    return !name.empty() && name != "." && name != ".."
        && name.find_first_of("/\\:") == std::string::npos
        && name.find('\0') == std::string::npos;
}

std::string read_cue(const std::string& path) {
    constexpr size_t max_size = 1024 * 1024;
    PfsImage file(path);
    if (file.fd < 0) return {};
    std::string text;
    char buffer[4096];
    while (true) {
        const int count = iomanX_read(file.fd, buffer, sizeof(buffer));
        if (count < 0 || text.size() + count > max_size) return {};
        if (count == 0) return text;
        text.append(buffer, count);
    }
}

CueTrack parse_cue(std::string text) {
    if (text.compare(0, 3, "\xef\xbb\xbf") == 0) text.erase(0, 3);
    std::istringstream lines(text);
    std::string line, filename;
    unsigned sector_size = 0;
    bool data_track = false;
    bool audio_in_file = false;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string keyword;
        fields >> keyword;
        keyword = to_upper(keyword);
        if (keyword == "FILE") {
            if (data_track) return {};
            audio_in_file = false;
            filename.clear();
            fields >> std::ws;
            if (fields.peek() == '"') {
                fields.get();
                std::getline(fields, filename, '"');
            } else {
                fields >> filename;
            }
            std::string type;
            fields >> type;
            if (to_upper(type) != "BINARY" || !safe_filename(filename)) filename.clear();
        } else if (keyword == "TRACK") {
            if (data_track) return {};
            unsigned number;
            std::string mode;
            if (!(fields >> number >> mode)) return {};
            mode = to_upper(mode);
            if (mode == "AUDIO") {
                audio_in_file = true;
                continue;
            }
            if (mode == "MODE1/2048") sector_size = 2048;
            else if (mode == "MODE2/2336") sector_size = 2336;
            else if (mode == "MODE1/2352" || mode == "MODE2/2352") sector_size = 2352;
            else return {};
            if (filename.empty() || (audio_in_file && sector_size != 2352)) return {};
            data_track = true;
        } else if (keyword == "INDEX" && data_track) {
            unsigned index;
            if (!(fields >> index)) return {};
            if (index != 1) continue;
            std::string time;
            fields >> time;
            unsigned minutes, seconds, frames;
            char trailing;
            if (time.size() != 8 || std::sscanf(time.c_str(), "%2u:%2u:%2u%c",
                    &minutes, &seconds, &frames, &trailing) != 3
                || minutes > 99 || seconds >= 60 || frames >= 75) return {};
            return {filename, (uint64_t(minutes * 60 + seconds) * 75 + frames) * sector_size};
        }
    }
    return {};
}

std::string identify(IsoSource& source) {
    Iso9660 iso{};
    if (!detect_iso_format(source, iso)) return {};
    uint32_t lba, size;
    if (find_system_cnf(source, iso, lba, size) && size > 0 && size <= 1024 * 1024) {
        std::vector<char> content(size);
        if (read_multi_sector(source, iso, lba, content.data(), size)) {
            std::istringstream config(std::string(content.begin(), content.end()));
            std::string line;
            while (std::getline(config, line)) {
                const auto equals = line.find('=');
                if (equals == std::string::npos) continue;
                std::istringstream key(to_upper(line.substr(0, equals)));
                std::string directive;
                key >> directive;
                if (directive != "BOOT" && directive != "BOOT2") continue;
                const auto value = to_upper(line.substr(equals + 1));
                auto id = find_id_in_buffer(value.data(), value.size());
                if (!id.empty()) return normalize_id(id);
            }
        }
    }
    return normalize_id(lookup_ps1_exception(source, iso));
}

// A single ASCII record keeps arbitrary ISO text out of the shell protocol.
std::string hex_bytes(const char* data, size_t count) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(count * 2);
    for (size_t i = 0; i < count; ++i) {
        const auto byte = static_cast<unsigned char>(data[i]);
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

void disc_info(IsoSource& image) {
    Iso9660 iso{};
    char descriptor[2048];
    if (!detect_iso_format(image, iso, descriptor)) {
        std::puts("PFS_DISCINFO_V1 INVALID_ISO");
        return;
    }
    iso.root_size = std::min<uint32_t>(iso.root_size, 128 * 2048);
    uint32_t lba = 0, size = 0;
    std::string config;
    if (find_system_cnf(image, iso, lba, size) && size) {
        config.resize(std::min<uint32_t>(size, 8192));
        if (!read_multi_sector(image, iso, lba, config.data(), config.size()))
            config.clear();
    }
    std::printf("PFS_DISCINFO_V1 %s %s\n", hex_bytes(descriptor, sizeof descriptor).c_str(),
                config.empty() ? "-" : hex_bytes(config.data(), config.size()).c_str());
}

void read_disc(const char* directory, const char* argument, bool info) {
    const char* tag = info ? "PFS_DISCINFO_V1" : "PFS_GAMEID_V1";
    try {
        std::string filename(argument);
        const auto extension_start = filename.rfind('.');
        const auto extension = extension_start == std::string::npos
            ? std::string{} : to_upper(filename.substr(extension_start));
        if (!safe_filename(filename) || (extension != ".CUE" && extension != ".BIN" && extension != ".VCD")) {
            std::printf("%s INVALID_INPUT\n", tag);
            return;
        }

        std::string parent = std::string("pfs0:") + directory;
        if (parent.back() != '/') parent += '/';
        // POPS VCD stores the raw CD sectors after a 1 MiB header.
        constexpr uint64_t pops_header_size = 1024 * 1024;
        CueTrack track{filename, extension == ".VCD" ? pops_header_size : 0};
        if (extension == ".CUE") {
            track = parse_cue(read_cue(parent + filename));
            if (track.filename.empty()) {
                std::printf("%s CUE_ERROR\n", tag);
                return;
            }
        }

        PfsImage image(parent + track.filename);
        if (image.fd < 0) {
            std::printf("%s OPEN_ERROR\n", tag);
            return;
        }
        image.base = track.offset;
        if (info) return disc_info(image);
        const auto id = identify(image);
        if (id.empty()) std::puts("PFS_GAMEID_V1 NO_ID");
        else std::puts(id.c_str());
    } catch (...) {
        std::printf("%s ERROR\n", tag);
    }
}

}  // namespace

extern "C" void pfs_gameid(const char* directory, const char* argument) {
    read_disc(directory, argument, false);
}

extern "C" void pfs_discinfo(const char* directory, const char* argument) {
    read_disc(directory, argument, true);
}
