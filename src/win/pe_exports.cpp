#include "pe_exports.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

namespace betteram::win {

namespace {

template <typename T>
[[nodiscard]] bool read_le(const std::vector<std::uint8_t>& buf, std::size_t off, T& out) noexcept {
    if (off + sizeof(T) > buf.size()) return false;
    std::memcpy(&out, buf.data() + off, sizeof(T));
    return true;
}

struct Section {
    std::uint32_t vaddr{0};
    std::uint32_t vsize{0};
    std::uint32_t raw_ptr{0};
    std::uint32_t raw_size{0};
};

[[nodiscard]] std::size_t rva_to_offset(std::uint32_t rva, const std::vector<Section>& secs) noexcept {
    for (const auto& s : secs) {
        const std::uint32_t span = std::max(s.vsize, s.raw_size);
        if (rva >= s.vaddr && rva < s.vaddr + span) {
            return static_cast<std::size_t>(s.raw_ptr) + static_cast<std::size_t>(rva - s.vaddr);
        }
    }
    return 0;
}

} // namespace

bool read_pe_exports(
    const std::filesystem::path& dll_path,
    std::unordered_set<std::string>& exports_out,
    std::string* error_out) {
    exports_out.clear();

    std::ifstream ifs(dll_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        if (error_out) *error_out = "Unable to open PE file: " + dll_path.string();
        return false;
    }

    const std::streamsize sz = ifs.tellg();
    if (sz < 0x40) {
        if (error_out) *error_out = "File too small to be a PE image";
        return false;
    }

    std::vector<std::uint8_t> data(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(data.data()), sz)) {
        if (error_out) *error_out = "Failed to read PE file bytes";
        return false;
    }

    if (data[0] != 'M' || data[1] != 'Z') {
        if (error_out) *error_out = "Missing MZ header";
        return false;
    }

    std::uint32_t pe_off = 0;
    if (!read_le(data, 0x3C, pe_off) || pe_off + 24 > data.size()) {
        if (error_out) *error_out = "Invalid PE header offset";
        return false;
    }
    if (data[pe_off] != 'P' || data[pe_off + 1] != 'E' || data[pe_off + 2] != 0 || data[pe_off + 3] != 0) {
        if (error_out) *error_out = "Missing PE signature";
        return false;
    }

    std::uint16_t num_sections = 0;
    std::uint16_t opt_size = 0;
    if (!read_le(data, pe_off + 6, num_sections) || !read_le(data, pe_off + 20, opt_size)) {
        if (error_out) *error_out = "Truncated COFF header";
        return false;
    }

    const std::size_t opt_off = static_cast<std::size_t>(pe_off) + 24;
    std::uint16_t magic = 0;
    if (!read_le(data, opt_off, magic)) {
        if (error_out) *error_out = "Missing optional header magic";
        return false;
    }

    const std::size_t dd_off = (magic == 0x20Bu) ? 112u : 96u;
    std::uint32_t export_rva = 0;
    std::uint32_t export_size = 0;
    if (!read_le(data, opt_off + dd_off, export_rva) || !read_le(data, opt_off + dd_off + 4, export_size)) {
        if (error_out) *error_out = "Missing export data directory";
        return false;
    }
    if (export_rva == 0 || export_size == 0) {
        return true; // Valid PE with zero exports.
    }

    const std::size_t sec_table = opt_off + opt_size;
    std::vector<Section> sections;
    sections.reserve(num_sections);
    for (std::uint16_t i = 0; i < num_sections; ++i) {
        const std::size_t s_off = sec_table + static_cast<std::size_t>(i) * 40u;
        Section s{};
        if (!read_le(data, s_off + 8, s.vsize) ||
            !read_le(data, s_off + 12, s.vaddr) ||
            !read_le(data, s_off + 16, s.raw_size) ||
            !read_le(data, s_off + 20, s.raw_ptr)) {
            if (error_out) *error_out = "Truncated section table";
            return false;
        }
        sections.push_back(s);
    }

    const std::size_t exp_off = rva_to_offset(export_rva, sections);
    if (exp_off == 0 || exp_off + 40 > data.size()) {
        if (error_out) *error_out = "Export directory RVA unmapped";
        return false;
    }

    std::uint32_t num_names = 0;
    std::uint32_t names_rva = 0;
    if (!read_le(data, exp_off + 24, num_names) || !read_le(data, exp_off + 32, names_rva)) {
        if (error_out) *error_out = "Truncated export directory";
        return false;
    }

    const std::size_t names_off = rva_to_offset(names_rva, sections);
    if (names_off == 0) {
        return true;
    }

    const std::uint32_t bounded_names = std::min<std::uint32_t>(num_names, 131072u);
    exports_out.reserve(bounded_names);
    for (std::uint32_t i = 0; i < bounded_names; ++i) {
        std::uint32_t sym_rva = 0;
        if (!read_le(data, names_off + static_cast<std::size_t>(i) * 4u, sym_rva)) break;
        const std::size_t sym_off = rva_to_offset(sym_rva, sections);
        if (sym_off == 0 || sym_off >= data.size()) continue;
        std::size_t end = sym_off;
        while (end < data.size() && data[end] != 0) ++end;
        if (end > sym_off) {
            exports_out.emplace(reinterpret_cast<const char*>(data.data() + sym_off), end - sym_off);
        }
    }
    return true;
}

} // namespace betteram::win
