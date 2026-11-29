#ifndef N64EMU_SOFTRDP_SIMD_H
#define N64EMU_SOFTRDP_SIMD_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef SOFTRDP_HAVE_SSE42
#include <stdatomic.h>
enum softrdp_x86_isa { SOFTRDP_ISA_SSE2 = 1, SOFTRDP_ISA_SSE42, SOFTRDP_ISA_AVX2 };
extern atomic_uint softrdp_x86_isa;
#endif

#if !defined(SOFTRDP_SCALAR) && (defined(__aarch64__) || defined(__ARM_NEON))
#include <sse2neon.h>
#define SR_NEON 1
#define SR_PACKED 1
#define SR_PACKED_MUL32 1
#elif !defined(SOFTRDP_SCALAR) && defined(__SSE2__)
#include <emmintrin.h>
#if defined(__SSSE3__)
#include <tmmintrin.h>
#endif
#if defined(__SSE4_1__)
#include <smmintrin.h>
#define SR_PACKED_MUL32 1
#endif
#if defined(__AVX2__)
#include <immintrin.h>
#define SR_AVX2 1
#endif
#define SR_PACKED 1
#endif

static inline int softrdp_has_sse42(void)
{
#if defined(SOFTRDP_FORCE_SSE2)
    return 0;
#elif defined(__i386__) || defined(__x86_64__)
    return __builtin_cpu_supports("sse4.2") != 0;
#else
    return 0;
#endif
}

#ifdef SR_PACKED
/* The input has a full-bit comparison mask in each 32-bit lane. */
static inline int sr_any_mask32(__m128i mask)
{
#ifdef SR_NEON
    const uint32x4_t lanes = vreinterpretq_u32_s64(mask);
#if defined(__aarch64__)
    return vmaxvq_u32(lanes) != 0;
#else
    const uint64x2_t halves = vreinterpretq_u64_u32(lanes);
    return (vgetq_lane_u64(halves, 0) | vgetq_lane_u64(halves, 1)) != 0;
#endif
#else
    return _mm_movemask_ps(_mm_castsi128_ps(mask)) != 0;
#endif
}

static inline int sr_all_mask32(__m128i mask)
{
#ifdef SR_NEON
#if defined(__aarch64__)
    return vminvq_u32(vreinterpretq_u32_s64(mask)) != 0;
#else
    return !sr_any_mask32(_mm_xor_si128(mask, _mm_set1_epi32(-1)));
#endif
#else
    return _mm_movemask_ps(_mm_castsi128_ps(mask)) == 15;
#endif
}

static inline __m128i sr_mul32(__m128i a, __m128i b)
{
#ifdef SR_PACKED_MUL32
    return _mm_mullo_epi32(a, b);
#else
    __m128i even = _mm_mul_epu32(a, b);
    __m128i odd = _mm_mul_epu32(_mm_srli_si128(a, 4), _mm_srli_si128(b, 4));
    return _mm_unpacklo_epi32(_mm_shuffle_epi32(even, 0x88), _mm_shuffle_epi32(odd, 0x88));
#endif
}

/* Signed 16-bit products cover every five-bit fraction, including negative
 * differences and the +16 rounding. */
static inline __m128i sr_blend4(__m128i a, __m128i b, __m128i fraction)
{
    const __m128i zero = _mm_setzero_si128();
    const __m128i al = _mm_unpacklo_epi8(a, zero), ah = _mm_unpackhi_epi8(a, zero);
    const __m128i dl = _mm_mullo_epi16(_mm_sub_epi16(_mm_unpacklo_epi8(b, zero), al), fraction);
    const __m128i dh = _mm_mullo_epi16(_mm_sub_epi16(_mm_unpackhi_epi8(b, zero), ah), fraction);
#ifdef SR_NEON
    const __m128i low = vreinterpretq_s64_s16(vrshrq_n_s16(vreinterpretq_s16_s64(dl), 5));
    const __m128i high = vreinterpretq_s64_s16(vrshrq_n_s16(vreinterpretq_s16_s64(dh), 5));
#else
    const __m128i round = _mm_set1_epi16(16);
    const __m128i low = _mm_srai_epi16(_mm_add_epi16(dl, round), 5);
    const __m128i high = _mm_srai_epi16(_mm_add_epi16(dh, round), 5);
#endif
    return _mm_packus_epi16(_mm_add_epi16(al, low), _mm_add_epi16(ah, high));
}
#endif

#ifdef SR_AVX2
static inline __m256i sr_blend8(__m256i a, __m256i b, __m256i fraction)
{
    const __m256i zero = _mm256_setzero_si256();
    const __m256i round = _mm256_set1_epi16(16);
    const __m256i lo = _mm256_unpacklo_epi8(a, zero);
    const __m256i hi = _mm256_unpackhi_epi8(a, zero);
    const __m256i dl = _mm256_mullo_epi16(_mm256_sub_epi16(_mm256_unpacklo_epi8(b, zero), lo), fraction);
    const __m256i dh = _mm256_mullo_epi16(_mm256_sub_epi16(_mm256_unpackhi_epi8(b, zero), hi), fraction);
    return _mm256_packus_epi16(
        _mm256_add_epi16(lo, _mm256_srai_epi16(_mm256_add_epi16(dl, round), 5)),
        _mm256_add_epi16(hi, _mm256_srai_epi16(_mm256_add_epi16(dh, round), 5)));
}
#endif

static inline void sr_blend_bytes(const uint8_t *a, const uint8_t *b,
                                  uint8_t *out, size_t bytes, unsigned fraction)
{
    size_t i = 0;
#ifdef SR_AVX2
    const __m256i fraction8 = _mm256_set1_epi16((short)fraction);
    for (; bytes - i >= 32; i += 32) {
        const __m256i x = _mm256_loadu_si256((const __m256i *)(a + i));
        const __m256i y = _mm256_loadu_si256((const __m256i *)(b + i));
        _mm256_storeu_si256((__m256i *)(out + i),
            fraction == 16 ? _mm256_avg_epu8(x, y) : sr_blend8(x, y, fraction8));
    }
#endif
#ifdef SR_PACKED
    if (fraction == 16) {
        for (; i + 16 <= bytes; i += 16) {
            const __m128i x = _mm_loadu_si128((const __m128i *)(a + i));
            const __m128i y = _mm_loadu_si128((const __m128i *)(b + i));
            _mm_storeu_si128((__m128i *)(out + i), _mm_avg_epu8(x, y));
        }
    } else {
        const __m128i f = _mm_set1_epi16((short)fraction);
        for (; i + 16 <= bytes; i += 16) {
            const __m128i x = _mm_loadu_si128((const __m128i *)(a + i));
            const __m128i y = _mm_loadu_si128((const __m128i *)(b + i));
            _mm_storeu_si128((__m128i *)(out + i), sr_blend4(x, y, f));
        }
    }
#endif
    for (; i < bytes; ++i)
        out[i] = (uint8_t)(a[i] + ((((int)b[i] - a[i]) * (int)fraction + 16) >> 5));
}

/* RGBA -> libretro XRGB8888; preserve alpha for the software-framebuffer API. */
/* Four independent byte channels. Both five-bit triangle-filter weights may
 * reach 32; the signed products, their sum and rounding fit in 16 bits. */
static inline uint32_t sr_bilerp_color32(uint32_t base,uint32_t edge_s,uint32_t edge_t,
                                       unsigned frac_s,unsigned frac_t)
{
#ifdef SR_PACKED
    const __m128i zero=_mm_setzero_si128();
    const __m128i a=_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)base),zero);
    const __m128i b=_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)edge_s),zero);
    const __m128i c=_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)edge_t),zero);
    const __m128i ds=_mm_mullo_epi16(_mm_sub_epi16(b,a),_mm_set1_epi16((short)frac_s));
    const __m128i dt=_mm_mullo_epi16(_mm_sub_epi16(c,a),_mm_set1_epi16((short)frac_t));
    const __m128i delta=_mm_srai_epi16(_mm_add_epi16(_mm_add_epi16(ds,dt),_mm_set1_epi16(16)),5);
    return (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(_mm_add_epi16(a,delta),zero));
#else
    uint32_t out=0;
    for(unsigned i=0;i<4;i++) {
        int a=(base>>(8*i))&255,b=(edge_s>>(8*i))&255,c=(edge_t>>(8*i))&255;
        int value=a+(((b-a)*(int)frac_s+(c-a)*(int)frac_t+16)>>5);
        if(value<0)value=0;if(value>255)value=255;
        out|=(uint32_t)value<<(8*i);
    }
    return out;
#endif
}

static inline void sr_bgra_pixels(const uint8_t *in, uint8_t *out, size_t pixels)
{
    size_t i = 0;
#ifdef SR_PACKED
    const __m128i ga = _mm_set1_epi32((int)0xff00ff00u);
    const __m128i rb = _mm_set1_epi32(0x00ff00ff);
    for (; i + 4 <= pixels; i += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(in + 4*i));
        __m128i q = _mm_or_si128(_mm_and_si128(v, ga),
            _mm_and_si128(_mm_or_si128(_mm_slli_epi32(v,16), _mm_srli_epi32(v,16)),rb));
        _mm_storeu_si128((__m128i *)(out + 4*i), q);
    }
#endif
    for (; i < pixels; ++i) {
        uint8_t r = in[4*i], g = in[4*i+1], b = in[4*i+2], a = in[4*i+3];
        out[4*i] = b; out[4*i+1] = g; out[4*i+2] = r; out[4*i+3] = a;
    }
}

/* The noise hash is modulo 2^32 at every multiply. Process four adjacent
 * positions without changing the absolute x/y/frame phase or scalar tail. */
static inline void sr_noise_block(uint32_t begin, uint32_t end, uint32_t frame_shift,
                                  uint32_t b1_shift, uint32_t a2_shift, uint16_t *out)
{
    uint32_t x = begin;
    const uint32_t prime = 1103515245u;
#ifdef SR_AVX2
    const __m256i prime8 = _mm256_set1_epi32((int)prime);
    const __m256i f8 = _mm256_set1_epi32((int)frame_shift);
    const __m256i b8 = _mm256_set1_epi32((int)b1_shift);
    const __m256i a8 = _mm256_set1_epi32((int)a2_shift);
    __m256i positions = _mm256_add_epi32(_mm256_set1_epi32((int)x), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    for (; end - x >= 8; x += 8) {
        __m256i n = _mm256_mullo_epi32(_mm256_xor_si256(f8, positions), prime8);
        positions = _mm256_add_epi32(positions, _mm256_set1_epi32(8));
        n = _mm256_mullo_epi32(_mm256_xor_si256(b8, n), prime8);
        n = _mm256_srli_epi32(_mm256_mullo_epi32(_mm256_xor_si256(a8, n), prime8), 16);
        const __m128i packed = _mm_packus_epi32(_mm256_castsi256_si128(n), _mm256_extracti128_si256(n, 1));
        _mm_storeu_si128((__m128i *)(out + x), packed);
    }
#endif
#ifdef SR_PACKED
    __m128i p = _mm_set1_epi32((int)prime), f = _mm_set1_epi32((int)frame_shift);
    __m128i b = _mm_set1_epi32((int)b1_shift), a = _mm_set1_epi32((int)a2_shift);
    __m128i position = _mm_add_epi32(_mm_set1_epi32((int)x), _mm_setr_epi32(0, 1, 2, 3));
    for (; x + 4 <= end; x += 4) {
        __m128i n = position;
        position = _mm_add_epi32(position, _mm_set1_epi32(4));
        n = sr_mul32(_mm_xor_si128(f, n), p);
        n = sr_mul32(_mm_xor_si128(b, n), p);
        n = _mm_srli_epi32(sr_mul32(_mm_xor_si128(a, n), p), 16);
        n = _mm_sub_epi32(n, _mm_set1_epi32(32768));
        n = _mm_add_epi16(_mm_packs_epi32(n,n), _mm_set1_epi16((short)0x8000));
#ifdef SR_NEON
        /* The first sample can start at any 16-bit position. */
        vst1_u8((uint8_t *)(out + x), vget_low_u8(vreinterpretq_u8_s64(n)));
#else
        _mm_storel_epi64((__m128i *)(out + x), n);
#endif
    }
#endif
    for (; x < end; ++x) {
        uint32_t c = (frame_shift ^ x) * prime;
        uint32_t b = (b1_shift ^ c) * prime;
        out[x] = (uint16_t)(((a2_shift ^ b) * prime) >> 16);
    }
}
#endif
