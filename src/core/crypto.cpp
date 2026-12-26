#include "betteram/core/crypto.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace betteram::core {

namespace {

constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffaU, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr std::array<std::uint64_t, 80> kSha512K = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

[[nodiscard]] constexpr std::uint32_t rotr32(std::uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32u - n));
}

[[nodiscard]] constexpr std::uint64_t rotr64(std::uint64_t x, unsigned n) noexcept {
    return (x >> n) | (x << (64u - n));
}

[[nodiscard]] std::uint32_t load_be32(const std::uint8_t* p) noexcept {
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
           (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
}

void store_be32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

[[nodiscard]] std::uint64_t load_be64(const std::uint8_t* p) noexcept {
    return (std::uint64_t(p[0]) << 56) | (std::uint64_t(p[1]) << 48) |
           (std::uint64_t(p[2]) << 40) | (std::uint64_t(p[3]) << 32) |
           (std::uint64_t(p[4]) << 24) | (std::uint64_t(p[5]) << 16) |
           (std::uint64_t(p[6]) << 8) | std::uint64_t(p[7]);
}

void store_be64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 7; i >= 0; --i) {
        p[7 - i] = static_cast<std::uint8_t>(v >> (i * 8));
    }
}

class Sha512Stream {
public:
    Sha512Stream() noexcept = default;

    void update(std::span<const std::uint8_t> data) noexcept {
        for (const std::uint8_t b : data) {
            buf_[buf_len_++] = b;
            total_bytes_ += 1;
            if (buf_len_ == 128) {
                compress(buf_.data());
                buf_len_ = 0;
            }
        }
    }

    [[nodiscard]] Sha512Digest finish() noexcept {
        const std::uint64_t bit_len_lo = total_bytes_ << 3;
        const std::uint64_t bit_len_hi = total_bytes_ >> 61;

        buf_[buf_len_++] = 0x80;
        if (buf_len_ > 112) {
            while (buf_len_ < 128) buf_[buf_len_++] = 0;
            compress(buf_.data());
            buf_len_ = 0;
        }
        while (buf_len_ < 112) buf_[buf_len_++] = 0;
        store_be64(buf_.data() + 112, bit_len_hi);
        store_be64(buf_.data() + 120, bit_len_lo);
        compress(buf_.data());

        Sha512Digest out{};
        for (std::size_t i = 0; i < 8; ++i) {
            store_be64(out.data() + i * 8, h_[i]);
        }
        return out;
    }

private:
    void compress(const std::uint8_t* block) noexcept {
        std::array<std::uint64_t, 80> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = load_be64(block + i * 8);
        }
        for (std::size_t i = 16; i < 80; ++i) {
            const std::uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
            const std::uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        std::uint64_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        std::uint64_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];

        for (std::size_t i = 0; i < 80; ++i) {
            const std::uint64_t s1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
            const std::uint64_t ch = (e & f) ^ ((~e) & g);
            const std::uint64_t temp1 = h + s1 + ch + kSha512K[i] + w[i];
            const std::uint64_t s0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
            const std::uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint64_t temp2 = s0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
        h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }

    std::array<std::uint64_t, 8> h_ = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
    };
    std::array<std::uint8_t, 128> buf_{};
    std::size_t buf_len_{0};
    std::uint64_t total_bytes_{0};
};

// ============================================================================
// RFC 8032 Ed25519 using radix-2^16 int64_t[16] field elements (portable MSVC)
// ============================================================================

using Gf = std::array<std::int64_t, 16>;

constexpr Gf kGf0 = {0};
constexpr Gf kGf1 = {1};
constexpr Gf kD = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203,
};
constexpr Gf kD2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406,
};
constexpr Gf kBaseX = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169,
};
constexpr Gf kBaseY = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
};
constexpr Gf kSqrtM1 = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83,
};

// Group order L (little-endian bytes)
constexpr std::array<std::uint8_t, 32> kOrderL = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
};

// Field prime p = 2^255 - 19 (little-endian bytes)
constexpr std::array<std::uint8_t, 32> kPrimeP = {
    0xed, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f,
};

void car25519(Gf& o) noexcept {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        const std::int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

void sel25519(Gf& p, Gf& q, int b) noexcept {
    const std::int64_t c = ~(static_cast<std::int64_t>(b) - 1);
    for (int i = 0; i < 16; ++i) {
        const std::int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

void pack25519(std::uint8_t* o, const Gf& n) noexcept {
    Gf m{};
    Gf t = n;
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const int b = static_cast<int>((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i] = static_cast<std::uint8_t>(t[i] & 0xff);
        o[2 * i + 1] = static_cast<std::uint8_t>(t[i] >> 8);
    }
}

void unpack25519(Gf& o, const std::uint8_t* n) noexcept {
    for (int i = 0; i < 16; ++i) {
        o[i] = static_cast<std::int64_t>(n[2 * i]) + (static_cast<std::int64_t>(n[2 * i + 1]) << 8);
    }
    o[15] &= 0x7fff;
}

Gf gf_add(const Gf& a, const Gf& b) noexcept {
    Gf o{};
    for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i];
    return o;
}

Gf gf_sub(const Gf& a, const Gf& b) noexcept {
    Gf o{};
    for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i];
    return o;
}

Gf gf_mul(const Gf& a, const Gf& b) noexcept {
    std::array<std::int64_t, 31> t{};
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (int i = 0; i < 15; ++i) {
        t[i] += 38 * t[i + 16];
    }
    Gf o{};
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    car25519(o);
    car25519(o);
    return o;
}

Gf gf_sq(const Gf& a) noexcept {
    return gf_mul(a, a);
}

Gf gf_inv(const Gf& i) noexcept {
    Gf c = i;
    for (int a = 253; a >= 0; --a) {
        c = gf_sq(c);
        if (a != 2 && a != 4) c = gf_mul(c, i);
    }
    return c;
}

Gf gf_pow2523(const Gf& i) noexcept {
    Gf c = i;
    for (int a = 250; a >= 0; --a) {
        c = gf_sq(c);
        if (a != 1) c = gf_mul(c, i);
    }
    return c;
}

int gf_neq(const Gf& a, const Gf& b) noexcept {
    std::array<std::uint8_t, 32> c{};
    std::array<std::uint8_t, 32> d{};
    pack25519(c.data(), a);
    pack25519(d.data(), b);
    return constant_time_equal(c, d) ? 0 : 1;
}

std::uint8_t gf_par(const Gf& a) noexcept {
    std::array<std::uint8_t, 32> d{};
    pack25519(d.data(), a);
    return d[0] & 1u;
}

// Check if 32-byte little-endian integer a < b.
bool le32_less_than(const std::uint8_t* a, const std::array<std::uint8_t, 32>& b) noexcept {
    for (int i = 31; i >= 0; --i) {
        if (a[i] < b[static_cast<std::size_t>(i)]) return true;
        if (a[i] > b[static_cast<std::size_t>(i)]) return false;
    }
    return false;
}

struct Point {
    Gf x{};
    Gf y{};
    Gf z{};
    Gf t{};
};

Point point_identity() noexcept {
    return Point{kGf0, kGf1, kGf1, kGf0};
}

Point point_base() noexcept {
    return Point{kBaseX, kBaseY, kGf1, gf_mul(kBaseX, kBaseY)};
}

Point point_add(const Point& p, const Point& q) noexcept {
    const Gf a = gf_mul(gf_sub(p.y, p.x), gf_sub(q.y, q.x));
    const Gf b = gf_mul(gf_add(p.y, p.x), gf_add(q.y, q.x));
    const Gf c = gf_mul(gf_mul(p.t, q.t), kD2);
    const Gf d = gf_mul(gf_add(p.z, p.z), q.z);
    const Gf e = gf_sub(b, a);
    const Gf f = gf_sub(d, c);
    const Gf g = gf_add(d, c);
    const Gf h = gf_add(b, a);

    return Point{
        gf_mul(e, f),
        gf_mul(h, g),
        gf_mul(g, f),
        gf_mul(e, h),
    };
}

void point_cswap(Point& p, Point& q, int b) noexcept {
    sel25519(p.x, q.x, b);
    sel25519(p.y, q.y, b);
    sel25519(p.z, q.z, b);
    sel25519(p.t, q.t, b);
}

Point point_scalarmult(const Point& q_in, const std::uint8_t* s) noexcept {
    Point p = point_identity();
    Point q = q_in;
    for (int i = 255; i >= 0; --i) {
        const int b = (s[i / 8] >> (i & 7)) & 1;
        point_cswap(p, q, b);
        q = point_add(q, p);
        p = point_add(p, p);
        point_cswap(p, q, b);
    }
    return p;
}

std::array<std::uint8_t, 32> point_pack(const Point& p) noexcept {
    const Gf zi = gf_inv(p.z);
    const Gf tx = gf_mul(p.x, zi);
    const Gf ty = gf_mul(p.y, zi);
    std::array<std::uint8_t, 32> r{};
    pack25519(r.data(), ty);
    r[31] ^= static_cast<std::uint8_t>(gf_par(tx) << 7);
    return r;
}

bool point_unpack_strict(Point& out, const std::uint8_t* s) noexcept {
    // Enforce RFC 8032 canonical y < p.
    std::array<std::uint8_t, 32> y_bytes{};
    std::memcpy(y_bytes.data(), s, 32);
    y_bytes[31] &= 0x7fu;
    if (!le32_less_than(y_bytes.data(), kPrimeP)) {
        return false;
    }

    Gf y{};
    unpack25519(y, s);
    const Gf num = gf_sub(gf_sq(y), kGf1);             // y^2 - 1
    const Gf den = gf_add(gf_mul(gf_sq(y), kD), kGf1); // d*y^2 + 1
    const Gf den2 = gf_sq(den);
    const Gf den4 = gf_sq(den2);
    const Gf den6 = gf_mul(den4, den2);
    const Gf t = gf_mul(gf_mul(num, den), gf_mul(den6, kGf1)); // u * v^7 = num * den^7
    Gf x = gf_mul(gf_mul(num, gf_mul(den2, den)), gf_pow2523(t)); // u * v^3 * (u * v^7)^((p-5)/8)

    Gf chk = gf_mul(den, gf_sq(x));
    if (gf_neq(chk, num)) {
        x = gf_mul(x, kSqrtM1);
        chk = gf_mul(den, gf_sq(x));
        if (gf_neq(chk, num)) {
            return false;
        }
    }

    const std::uint8_t sign_bit = static_cast<std::uint8_t>((s[31] >> 7) & 1u);
    // Reject non-canonical x == 0 with sign_bit == 1 per RFC 8032.
    if (gf_neq(x, kGf0) == 0 && sign_bit != 0) {
        return false;
    }

    if (gf_par(x) != sign_bit) {
        x = gf_sub(kGf0, x);
    }

    out = Point{x, y, kGf1, gf_mul(x, y)};
    return true;
}

// Reduce a 64-byte little-endian integer modulo L into 32 bytes.
std::array<std::uint8_t, 32> scalar_reduce64(std::span<const std::uint8_t, 64> x_in) noexcept {
    std::array<std::int64_t, 64> x{};
    for (std::size_t i = 0; i < 64; ++i) {
        x[i] = static_cast<std::int64_t>(x_in[i]);
    }
    for (int i = 63; i >= 32; --i) {
        std::int64_t carry = 0;
        const int base = i - 32;
        for (int j = base; j < i - 12; ++j) {
            x[static_cast<std::size_t>(j)] += carry - 16 * x[static_cast<std::size_t>(i)] * static_cast<std::int64_t>(kOrderL[static_cast<std::size_t>(j - base)]);
            carry = (x[static_cast<std::size_t>(j)] + 128) >> 8;
            x[static_cast<std::size_t>(j)] -= carry << 8;
        }
        x[static_cast<std::size_t>(i - 12)] += carry;
        x[static_cast<std::size_t>(i)] = 0;
    }
    std::int64_t carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[static_cast<std::size_t>(j)] += carry - (x[31] >> 4) * static_cast<std::int64_t>(kOrderL[static_cast<std::size_t>(j)]);
        carry = x[static_cast<std::size_t>(j)] >> 8;
        x[static_cast<std::size_t>(j)] &= 255;
    }
    for (int j = 0; j < 32; ++j) {
        x[static_cast<std::size_t>(j)] -= carry * static_cast<std::int64_t>(kOrderL[static_cast<std::size_t>(j)]);
    }
    std::array<std::uint8_t, 32> out{};
    for (int i = 0; i < 32; ++i) {
        if (i + 1 < 32) {
            x[static_cast<std::size_t>(i + 1)] += x[static_cast<std::size_t>(i)] >> 8;
        }
        out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(x[static_cast<std::size_t>(i)] & 255);
    }
    return out;
}

// Compute (a * b + c) mod L where a, b, c are 32-byte little-endian scalars.
std::array<std::uint8_t, 32> scalar_muladd(
    const std::array<std::uint8_t, 32>& a,
    const std::array<std::uint8_t, 32>& b,
    const std::array<std::uint8_t, 32>& c) noexcept {
    std::array<std::uint64_t, 64> prod{};
    for (std::size_t i = 0; i < 32; ++i) {
        prod[i] = c[i];
    }
    for (std::size_t i = 0; i < 32; ++i) {
        for (std::size_t j = 0; j < 32; ++j) {
            prod[i + j] += std::uint64_t(a[i]) * std::uint64_t(b[j]);
        }
    }
    std::array<std::uint8_t, 64> bytes{};
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint64_t sum = prod[i] + carry;
        bytes[i] = static_cast<std::uint8_t>(sum & 0xffu);
        carry = sum >> 8;
    }
    return scalar_reduce64(bytes);
}

} // namespace

bool constant_time_equal(
    std::span<const std::uint8_t> a,
    std::span<const std::uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    std::uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

Sha256Digest sha256(std::span<const std::uint8_t> data) noexcept {
    std::array<std::uint32_t, 8> h = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    auto compress = [&h](const std::uint8_t* block) noexcept {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16; ++i) w[i] = load_be32(block + i * 4);
        for (std::size_t i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (std::size_t i = 0; i < 64; ++i) {
            const std::uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t t1 = hh + s1 + ch + kSha256K[i] + w[i];
            const std::uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    std::size_t offset = 0;
    while (data.size() - offset >= 64) {
        compress(data.data() + offset);
        offset += 64;
    }

    std::array<std::uint8_t, 64> tail{};
    const std::size_t rem = data.size() - offset;
    if (rem > 0) std::memcpy(tail.data(), data.data() + offset, rem);
    tail[rem] = 0x80;
    if (rem >= 56) {
        compress(tail.data());
        tail.fill(0);
    }
    const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) << 3;
    store_be64(tail.data() + 56, bit_len);
    compress(tail.data());

    Sha256Digest out{};
    for (std::size_t i = 0; i < 8; ++i) store_be32(out.data() + i * 4, h[i]);
    return out;
}

Sha256Digest sha256(std::string_view data) noexcept {
    return sha256(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
}

Sha512Digest sha512(std::span<const std::uint8_t> data) noexcept {
    Sha512Stream s;
    s.update(data);
    return s.finish();
}

Sha512Digest sha512(std::string_view data) noexcept {
    return sha512(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
}

Ed25519PublicKey ed25519_public_key_from_seed(const Ed25519Seed& seed) noexcept {
    Sha512Digest h = sha512(seed);
    h[0] &= 248u;
    h[31] &= 127u;
    h[31] |= 64u;
    const Point a = point_scalarmult(point_base(), h.data());
    return point_pack(a);
}

Ed25519Signature ed25519_sign(
    const Ed25519Seed& seed,
    std::span<const std::uint8_t> message) noexcept {
    Sha512Digest az = sha512(seed);
    az[0] &= 248u;
    az[31] &= 127u;
    az[31] |= 64u;

    std::array<std::uint8_t, 32> scalar_a{};
    std::memcpy(scalar_a.data(), az.data(), 32);
    const Ed25519PublicKey pub = point_pack(point_scalarmult(point_base(), scalar_a.data()));

    // r = SHA-512(prefix || M) mod L
    Sha512Stream r_hash;
    r_hash.update(std::span<const std::uint8_t>(az.data() + 32, 32));
    r_hash.update(message);
    const Sha512Digest r_digest = r_hash.finish();
    const std::array<std::uint8_t, 32> r = scalar_reduce64(r_digest);

    // R = r * B
    const std::array<std::uint8_t, 32> r_enc = point_pack(point_scalarmult(point_base(), r.data()));

    // k = SHA-512(R || A || M) mod L
    Sha512Stream k_hash;
    k_hash.update(r_enc);
    k_hash.update(pub);
    k_hash.update(message);
    const Sha512Digest k_digest = k_hash.finish();
    const std::array<std::uint8_t, 32> k = scalar_reduce64(k_digest);

    // S = (r + k * a) mod L
    const std::array<std::uint8_t, 32> s = scalar_muladd(k, scalar_a, r);

    Ed25519Signature sig{};
    std::memcpy(sig.data(), r_enc.data(), 32);
    std::memcpy(sig.data() + 32, s.data(), 32);
    return sig;
}

bool ed25519_verify(
    const Ed25519PublicKey& public_key,
    std::span<const std::uint8_t> message,
    const Ed25519Signature& signature) noexcept {
    // Reject non-canonical S >= L (prevents signature malleability).
    if (!le32_less_than(signature.data() + 32, kOrderL)) {
        return false;
    }

    Point a_pt{};
    if (!point_unpack_strict(a_pt, public_key.data())) {
        return false;
    }

    Point r_pt{};
    if (!point_unpack_strict(r_pt, signature.data())) {
        return false;
    }

    // k = SHA-512(R || A || M) mod L
    Sha512Stream k_hash;
    k_hash.update(std::span<const std::uint8_t>(signature.data(), 32));
    k_hash.update(public_key);
    k_hash.update(message);
    const Sha512Digest k_digest = k_hash.finish();
    const std::array<std::uint8_t, 32> k = scalar_reduce64(k_digest);

    // Check [S]B == R + [k]A by verifying [S]B == R + [k]A in packed canonical form.
    const Point lhs = point_scalarmult(point_base(), signature.data() + 32);
    const Point rhs = point_add(r_pt, point_scalarmult(a_pt, k.data()));

    const auto lhs_enc = point_pack(lhs);
    const auto rhs_enc = point_pack(rhs);
    return constant_time_equal(lhs_enc, rhs_enc);
}

std::string to_hex_lower(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 0x0fu]);
    }
    return out;
}

bool from_hex(std::string_view hex, std::span<std::uint8_t> out) noexcept {
    if (hex.size() != out.size() * 2) return false;
    auto nib = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
        if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
        return -1;
    };
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nib(hex[2 * i]);
        const int lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

void PinnedTrustStore::add_key(std::string key_id, Ed25519PublicKey pubkey) {
    keys_.insert_or_assign(std::move(key_id), pubkey);
}

void PinnedTrustStore::revoke_key(std::string_view key_id) {
    keys_.erase(std::string(key_id));
}

std::optional<Ed25519PublicKey> PinnedTrustStore::find(std::string_view key_id) const {
    const auto it = keys_.find(std::string(key_id));
    if (it == keys_.end()) return std::nullopt;
    return it->second;
}

bool PinnedTrustStore::verify(
    std::string_view key_id,
    std::span<const std::uint8_t> message,
    const Ed25519Signature& signature) const noexcept {
    const auto key = find(key_id);
    if (!key) return false;
    return ed25519_verify(*key, message, signature);
}

} // namespace betteram::core
