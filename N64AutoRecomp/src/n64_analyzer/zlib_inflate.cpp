#include "n64_analyzer/zlib_inflate.hpp"
#include <array>

namespace n64 {
namespace {

struct BitReader {
    const uint8_t* data;
    size_t size;
    size_t byte_pos = 0;
    uint32_t bit_buf = 0;
    int bit_cnt = 0;

    bool fill(int n) {
        while (bit_cnt < n) {
            if (byte_pos >= size) return false;
            bit_buf |= static_cast<uint32_t>(data[byte_pos++]) << bit_cnt;
            bit_cnt += 8;
        }
        return true;
    }
    bool read(int n, uint32_t& out) {
        if (!fill(n)) return false;
        out = bit_buf & ((1u << n) - 1u);
        bit_buf >>= n;
        bit_cnt -= n;
        return true;
    }
    void align_byte() {
        int drop = bit_cnt & 7;
        bit_buf >>= drop;
        bit_cnt -= drop;
    }
};

struct HuffTable {
    std::array<uint16_t, 16> count{};
    std::array<uint16_t, 320> symbols{};
    int max_bits = 0;

    bool build(const uint8_t* lengths, int num_syms) {
        count.fill(0);
        max_bits = 0;
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] > 15) return false;
            if (lengths[i] > 0) {
                count[lengths[i]]++;
                if (lengths[i] > max_bits) max_bits = lengths[i];
            }
        }
        if (max_bits == 0) return true;
        std::array<uint16_t, 16> offs{};
        uint16_t sum = 0;
        for (int b = 1; b <= 15; ++b) { offs[b] = sum; sum += count[b]; }
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] > 0) symbols[offs[lengths[i]]++] = static_cast<uint16_t>(i);
        }
        return true;
    }

    bool decode(BitReader& br, int& sym) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= max_bits; ++len) {
            uint32_t bit = 0;
            if (!br.read(1, bit)) return false;
            code = (code << 1) | static_cast<int>(bit);
            int c = count[len];
            if (code - c < first) {
                sym = symbols[index + (code - first)];
                return true;
            }
            index += c;
            first = (first + c) << 1;
        }
        return false;
    }
};

} // namespace
bool inflate_zlib_stream(const uint8_t* src, size_t src_len,
                         std::vector<uint8_t>& dst, size_t& bytes_consumed,
                         size_t max_out) {
    if (src_len < 6) return false;
    uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0F) != 8 || ((static_cast<uint16_t>(cmf) * 256 + flg) % 31) != 0) return false;

    size_t hdr_len = (flg & 0x20) ? 6 : 2;
    if (src_len <= hdr_len + 4) return false;

    BitReader br{src + hdr_len, src_len - hdr_len};
    dst.clear();

    static constexpr uint16_t kLenBase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static constexpr uint8_t kLenExtra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static constexpr uint16_t kDistBase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static constexpr uint8_t kDistExtra[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static constexpr uint8_t kClOrder[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.read(1, bfinal) || !br.read(2, btype)) return false;

        if (btype == 0) {
            br.align_byte();
            if (br.byte_pos + 4 > br.size) return false;
            uint16_t len = br.data[br.byte_pos] | (br.data[br.byte_pos + 1] << 8);
            uint16_t nlen = br.data[br.byte_pos + 2] | (br.data[br.byte_pos + 3] << 8);
            br.byte_pos += 4;
            if ((len ^ 0xFFFFu) != nlen || br.byte_pos + len > br.size || dst.size() + len > max_out) return false;
            dst.insert(dst.end(), br.data + br.byte_pos, br.data + br.byte_pos + len);
            br.byte_pos += len;
        } else if (btype == 1 || btype == 2) {
            HuffTable lit_tbl, dist_tbl;
            if (btype == 1) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                lit_tbl.build(ll, 288);
                dist_tbl.build(dl, 32);
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.read(5, hlit) || !br.read(5, hdist) || !br.read(4, hclen)) return false;
                hlit += 257; hdist += 1; hclen += 4;
                uint8_t cl_lens[19]{};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!br.read(3, v)) return false;
                    cl_lens[kClOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTable cl_tbl;
                if (!cl_tbl.build(cl_lens, 19)) return false;
                std::vector<uint8_t> lengths(hlit + hdist, 0);
                uint32_t idx = 0;
                while (idx < hlit + hdist) {
                    int sym = 0;
                    if (!cl_tbl.decode(br, sym)) return false;
                    if (sym < 16) lengths[idx++] = static_cast<uint8_t>(sym);
                    else if (sym == 16) {
                        uint32_t rep = 0;
                        if (idx == 0 || !br.read(2, rep)) return false;
                        rep += 3;
                        uint8_t prev = lengths[idx - 1];
                        while (rep-- && idx < lengths.size()) lengths[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!br.read(3, rep)) return false;
                        rep += 3;
                        while (rep-- && idx < lengths.size()) lengths[idx++] = 0;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!br.read(7, rep)) return false;
                        rep += 11;
                        while (rep-- && idx < lengths.size()) lengths[idx++] = 0;
                    } else return false;
                }
                if (!lit_tbl.build(lengths.data(), static_cast<int>(hlit)) ||
                    !dist_tbl.build(lengths.data() + hlit, static_cast<int>(hdist))) return false;
            }

            while (true) {
                int sym = 0;
                if (!lit_tbl.decode(br, sym)) return false;
                if (sym < 256) {
                    if (dst.size() + 1 > max_out) return false;
                    dst.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else if (sym <= 285) {
                    int lidx = sym - 257;
                    uint32_t extra = 0;
                    if (kLenExtra[lidx] > 0 && !br.read(kLenExtra[lidx], extra)) return false;
                    uint32_t length = kLenBase[lidx] + extra;
                    int dsym = 0;
                    if (!dist_tbl.decode(br, dsym) || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (kDistExtra[dsym] > 0 && !br.read(kDistExtra[dsym], dextra)) return false;
                    uint32_t dist = kDistBase[dsym] + dextra;
                    if (dist > dst.size() || dst.size() + length > max_out) return false;
                    size_t copy_from = dst.size() - dist;
                    for (uint32_t k = 0; k < length; ++k) dst.push_back(dst[copy_from + k]);
                } else return false;
            }
        } else return false;
    } while (!bfinal);

    br.align_byte();
    size_t unused_bytes = static_cast<size_t>(br.bit_cnt / 8);
    if (br.byte_pos < unused_bytes) return false;
    size_t stream_end = hdr_len + (br.byte_pos - unused_bytes) + 4;
    if (stream_end > src_len) return false;
    bytes_consumed = stream_end;
    return true;
}

} // namespace n64
