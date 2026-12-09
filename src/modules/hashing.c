/* hashlib (md5, sha1, sha224, sha256, sha384, sha512) and base64. Strings are hashed and
   encoded as their UTF-8 bytes. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../builtins.h"
#include "../memory.h"
#include "../object.h"
#include "../util.h"
#include "../vm.h"
#include "modules.h"

/* ------------------------------------------------------------------ */
/* digests                                                             */
/* ------------------------------------------------------------------ */

typedef enum { H_MD5, H_SHA1, H_SHA224, H_SHA256, H_SHA384, H_SHA512 } HashKind;

typedef struct {
    HashKind kind;
    uint64_t length;        /* bytes hashed */
    unsigned char buf[128];
    int used;
    uint32_t h32[8];
    uint64_t h64[8];
} HashState;

static uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint64_t ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

static void md5Block(HashState* s, const unsigned char* p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                              14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] | ((uint32_t)p[4 * i + 1] << 8) | ((uint32_t)p[4 * i + 2] << 16) | ((uint32_t)p[4 * i + 3] << 24);
    uint32_t a = s->h32[0], b = s->h32[1], c = s->h32[2], d = s->h32[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
        else { f = c ^ (b | ~d); g = (7 * i) % 16; }
        uint32_t t = d;
        d = c;
        c = b;
        b = b + rol32(a + f + K[i] + w[g], R[i]);
        a = t;
    }
    s->h32[0] += a; s->h32[1] += b; s->h32[2] += c; s->h32[3] += d;
}

static void sha1Block(HashState* s, const unsigned char* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = s->h32[0], b = s->h32[1], c = s->h32[2], d = s->h32[3], e = s->h32[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    s->h32[0] += a; s->h32[1] += b; s->h32[2] += c; s->h32[3] += d; s->h32[4] += e;
}

static void sha256Block(HashState* s, const unsigned char* p) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h32[0], b = s->h32[1], c = s->h32[2], d = s->h32[3];
    uint32_t e = s->h32[4], f = s->h32[5], g = s->h32[6], h = s->h32[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h32[0] += a; s->h32[1] += b; s->h32[2] += c; s->h32[3] += d;
    s->h32[4] += e; s->h32[5] += f; s->h32[6] += g; s->h32[7] += h;
}

static void sha512Block(HashState* s, const unsigned char* p) {
    static const uint64_t K[80] = {
        0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
        0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
        0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
        0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
        0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
        0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
        0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
        0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
        0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
        0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
        0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
        0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
        0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        uint64_t v = 0;
        for (int k = 0; k < 8; k++) v = (v << 8) | p[8 * i + k];
        w[i] = v;
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = s->h64[0], b = s->h64[1], c = s->h64[2], d = s->h64[3];
    uint64_t e = s->h64[4], f = s->h64[5], g = s->h64[6], h = s->h64[7];
    for (int i = 0; i < 80; i++) {
        uint64_t t1 = h + (ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint64_t t2 = (ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h64[0] += a; s->h64[1] += b; s->h64[2] += c; s->h64[3] += d;
    s->h64[4] += e; s->h64[5] += f; s->h64[6] += g; s->h64[7] += h;
}

static int blockSize(HashKind k) { return k >= H_SHA384 ? 128 : 64; }

static int digestSize(HashKind k) {
    switch (k) {
        case H_MD5: return 16;
        case H_SHA1: return 20;
        case H_SHA224: return 28;
        case H_SHA256: return 32;
        case H_SHA384: return 48;
        default: return 64;
    }
}

static void hashInit(HashState* s, HashKind k) {
    memset(s, 0, sizeof *s);
    s->kind = k;
    static const uint32_t md5[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    static const uint32_t sha1[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    static const uint32_t sha224[8] = {0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939, 0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4};
    static const uint32_t sha256[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static const uint64_t sha384[8] = {0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
                                       0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL};
    static const uint64_t sha512[8] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
                                       0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    switch (k) {
        case H_MD5: memcpy(s->h32, md5, sizeof md5); break;
        case H_SHA1: memcpy(s->h32, sha1, sizeof sha1); break;
        case H_SHA224: memcpy(s->h32, sha224, sizeof sha224); break;
        case H_SHA256: memcpy(s->h32, sha256, sizeof sha256); break;
        case H_SHA384: memcpy(s->h64, sha384, sizeof sha384); break;
        case H_SHA512: memcpy(s->h64, sha512, sizeof sha512); break;
    }
}

static void hashBlock(HashState* s, const unsigned char* p) {
    switch (s->kind) {
        case H_MD5: md5Block(s, p); break;
        case H_SHA1: sha1Block(s, p); break;
        case H_SHA224: case H_SHA256: sha256Block(s, p); break;
        default: sha512Block(s, p); break;
    }
}

static void hashUpdate(HashState* s, const unsigned char* data, size_t n) {
    int bs = blockSize(s->kind);
    s->length += n;
    while (n > 0) {
        size_t take = (size_t)(bs - s->used);
        if (take > n) take = n;
        memcpy(s->buf + s->used, data, take);
        s->used += (int)take;
        data += take;
        n -= take;
        if (s->used == bs) {
            hashBlock(s, s->buf);
            s->used = 0;
        }
    }
}

/* the digest of a copy of s (s itself can go on being updated) */
static int hashFinal(const HashState* in, unsigned char* out) {
    HashState s = *in;
    int bs = blockSize(s.kind);
    int lenBytes = bs == 128 ? 16 : 8;
    uint64_t bits = s.length * 8;
    unsigned char pad = 0x80;
    uint64_t savedLen = s.length;
    hashUpdate(&s, &pad, 1);
    unsigned char zero = 0;
    while (s.used != bs - lenBytes) hashUpdate(&s, &zero, 1);
    unsigned char lenb[16] = {0};
    if (s.kind == H_MD5) {
        for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (8 * i));
    } else {
        for (int i = 0; i < 8; i++) lenb[lenBytes - 1 - i] = (unsigned char)(bits >> (8 * i));
    }
    hashUpdate(&s, lenb, (size_t)lenBytes);
    (void)savedLen;
    int n = digestSize(s.kind);
    for (int i = 0; i < n; i++) {
        if (s.kind == H_MD5) out[i] = (unsigned char)(s.h32[i / 4] >> (8 * (i % 4)));
        else if (s.kind <= H_SHA256) out[i] = (unsigned char)(s.h32[i / 4] >> (24 - 8 * (i % 4)));
        else out[i] = (unsigned char)(s.h64[i / 8] >> (56 - 8 * (i % 8)));
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* hashlib                                                             */
/* ------------------------------------------------------------------ */

static ObjClass* hashClass;
static const char* const hashNames[] = {"md5", "sha1", "sha224", "sha256", "sha384", "sha512"};

static bool getHash(Value v, HashState** out) {
    if (!IS_INSTANCE(v) || AS_INSTANCE(v)->klass != hashClass || !AS_INSTANCE(v)->foreign)
        return vm_raise(vm.typeError, "expected a hash object");
    *out = (HashState*)AS_INSTANCE(v)->foreign;
    return true;
}

static bool hashData(HashState* s, Value v) {
    if (IS_STRING(v)) {
        hashUpdate(s, (const unsigned char*)AS_CSTRING(v), (size_t)AS_STRING(v)->length);
        return true;
    }
    if (IS_SEQ(v)) {   /* a list of byte values */
        ObjList* l = AS_LIST(v);
        for (int i = 0; i < l->items.count; i++) {
            if (!IS_INT(l->items.values[i])) return vm_raise(vm.typeError, "bytes must be ints in range(256)");
            unsigned char b = (unsigned char)AS_INT(l->items.values[i]);
            hashUpdate(s, &b, 1);
        }
        return true;
    }
    return vm_raise(vm.typeError, "data to hash must be str or a list of bytes, not %s", valueTypeName(v));
}

static bool newHash(HashKind k, int argc, Value* args, Value* result) {
    HashState* s = (HashState*)malloc(sizeof(HashState));
    hashInit(s, k);
    ObjInstance* in = newInstance(hashClass);
    in->foreign = s;
    in->foreignFree = free;
    vm_pushRoot(OBJ_VAL(in));
    defineValue(&in->fields, "name", OBJ_VAL(cstr(hashNames[k])));
    tableSetStr(&in->fields, cstr("digest_size"), INT_VAL(digestSize(k)));
    tableSetStr(&in->fields, cstr("block_size"), INT_VAL(blockSize(k)));
    vm_popRoot();
    Value data;
    if (argc > 0 && !hashData(s, args[0])) return false;
    if (argc == 0 && getKwarg("data", &data) && !hashData(s, data)) return false;
    RETURN(OBJ_VAL(in));
}

NATIVE(h_md5) { return newHash(H_MD5, argc, args, result); }
NATIVE(h_sha1) { return newHash(H_SHA1, argc, args, result); }
NATIVE(h_sha224) { return newHash(H_SHA224, argc, args, result); }
NATIVE(h_sha256) { return newHash(H_SHA256, argc, args, result); }
NATIVE(h_sha384) { return newHash(H_SHA384, argc, args, result); }
NATIVE(h_sha512) { return newHash(H_SHA512, argc, args, result); }

NATIVE(h_new) {
    ObjString* name;
    if (!argString(args[0], "new", 1, &name)) return false;
    for (int k = 0; k < 6; k++)
        if (strcmp(name->chars, hashNames[k]) == 0) return newHash((HashKind)k, argc - 1, args + 1, result);
    return vm_raise(vm.valueError, "unsupported hash type %s", name->chars);
}

NATIVE(hm_update) {
    UNUSED;
    HashState* s;
    if (!getHash(args[0], &s) || !hashData(s, args[1])) return false;
    RETURN(NIL_VAL);
}

NATIVE(hm_hexdigest) {
    UNUSED;
    HashState* s;
    if (!getHash(args[0], &s)) return false;
    unsigned char d[64];
    int n = hashFinal(s, d);
    char hex[129];
    for (int i = 0; i < n; i++) {
        static const char digits[] = "0123456789abcdef";
        hex[2 * i] = digits[d[i] >> 4];
        hex[2 * i + 1] = digits[d[i] & 15];
    }
    RETURN(OBJ_VAL(copyString(hex, 2 * n)));
}

NATIVE(hm_digest) {
    UNUSED;
    HashState* s;
    if (!getHash(args[0], &s)) return false;
    unsigned char d[64];
    int n = hashFinal(s, d);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < n; i++) listAppend(l, INT_VAL(d[i]));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(hm_copy) {
    UNUSED;
    HashState* s;
    if (!getHash(args[0], &s)) return false;
    Value copy;
    if (!newHash(s->kind, 0, NULL, &copy)) return false;
    *(HashState*)AS_INSTANCE(copy)->foreign = *s;
    RETURN(copy);
}

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

static ObjModule* initHashlib(void) {
    ObjModule* m = makeModule("hashlib");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    hashClass = defineNativeClass(g, "Hash", NULL);
    vm_addObjRoot((Obj**)&hashClass);
    defineNative(&hashClass->methods, "update", hm_update, 2, 2);
    defineNative(&hashClass->methods, "hexdigest", hm_hexdigest, 1, 1);
    defineNative(&hashClass->methods, "digest", hm_digest, 1, 1);
    defineNative(&hashClass->methods, "copy", hm_copy, 1, 1);
    defineNative(g, "md5", h_md5, 0, 1);
    defineNative(g, "sha1", h_sha1, 0, 1);
    defineNative(g, "sha224", h_sha224, 0, 1);
    defineNative(g, "sha256", h_sha256, 0, 1);
    defineNative(g, "sha384", h_sha384, 0, 1);
    defineNative(g, "sha512", h_sha512, 0, 1);
    defineNative(g, "new", h_new, 1, 2);
    ObjList* algos = newList();
    defineValue(g, "algorithms_available", OBJ_VAL(algos));
    for (int k = 0; k < 6; k++) listAppend(algos, OBJ_VAL(cstr(hashNames[k])));
    vm_pop();
    return m;
}

/* ------------------------------------------------------------------ */
/* base64                                                              */
/* ------------------------------------------------------------------ */

static const char b64std[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char b64url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/* the bytes of a str or of a list of ints, malloc'd */
static bool bytesOf(Value v, unsigned char** out, int* n) {
    if (IS_STRING(v)) {
        *n = AS_STRING(v)->length;
        *out = (unsigned char*)malloc((size_t)*n + 1);
        memcpy(*out, AS_CSTRING(v), (size_t)*n);
        return true;
    }
    if (IS_SEQ(v)) {
        ObjList* l = AS_LIST(v);
        *n = l->items.count;
        *out = (unsigned char*)malloc((size_t)*n + 1);
        for (int i = 0; i < *n; i++) {
            if (!IS_INT(l->items.values[i])) { free(*out); return vm_raise(vm.typeError, "bytes must be ints in range(256)"); }
            (*out)[i] = (unsigned char)AS_INT(l->items.values[i]);
        }
        return true;
    }
    return vm_raise(vm.typeError, "expected str or a list of bytes, not %s", valueTypeName(v));
}

static bool encode64(Value v, const char* alphabet, Value* result) {
    unsigned char* d;
    int n;
    if (!bytesOf(v, &d, &n)) return false;
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < n; i += 3) {
        uint32_t x = (uint32_t)d[i] << 16;
        if (i + 1 < n) x |= (uint32_t)d[i + 1] << 8;
        if (i + 2 < n) x |= d[i + 2];
        sb_putc(&sb, alphabet[(x >> 18) & 63]);
        sb_putc(&sb, alphabet[(x >> 12) & 63]);
        sb_putc(&sb, i + 1 < n ? alphabet[(x >> 6) & 63] : '=');
        sb_putc(&sb, i + 2 < n ? alphabet[x & 63] : '=');
    }
    free(d);
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(s));
}

static int b64value(char c, bool url) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == (url ? '-' : '+') || (!url && c == '-')) return 62;
    if (c == (url ? '_' : '/') || (!url && c == '_')) return 63;
    return -1;
}

static bool decode64(Value v, bool url, Value* result) {
    ObjString* s;
    if (!argString(v, "b64decode", 1, &s)) return false;
    StrBuf sb;
    sb_init(&sb);
    uint32_t acc = 0;
    int bits = 0, count = 0;
    for (int i = 0; i < s->length; i++) {
        char c = s->chars[i];
        if (c == '=') break;
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        int x = b64value(c, url);
        if (x < 0) {
            sb_free(&sb);
            return vm_raise(vm.valueError, "invalid base64 character '%c'", c);
        }
        acc = (acc << 6) | (uint32_t)x;
        bits += 6;
        count++;
        if (bits >= 8) {
            bits -= 8;
            sb_putc(&sb, (char)((acc >> bits) & 0xFF));
        }
    }
    if (count % 4 == 1) {
        sb_free(&sb);
        return vm_raise(vm.valueError, "invalid base64 input (incorrect padding)");
    }
    ObjString* out = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(out));
}

NATIVE(b_b64encode) { UNUSED; return encode64(args[0], b64std, result); }
NATIVE(b_b64decode) { UNUSED; return decode64(args[0], false, result); }
NATIVE(b_urlsafe_b64encode) { UNUSED; return encode64(args[0], b64url, result); }
NATIVE(b_urlsafe_b64decode) { UNUSED; return decode64(args[0], true, result); }

NATIVE(b_b16encode) {
    UNUSED;
    unsigned char* d;
    int n;
    if (!bytesOf(args[0], &d, &n)) return false;
    char* hex = (char*)malloc((size_t)n * 2 + 1);
    for (int i = 0; i < n; i++) {
        static const char digits[] = "0123456789ABCDEF";
        hex[2 * i] = digits[d[i] >> 4];
        hex[2 * i + 1] = digits[d[i] & 15];
    }
    free(d);
    ObjString* s = copyString(hex, 2 * n);
    free(hex);
    RETURN(OBJ_VAL(s));
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

NATIVE(b_b16decode) {
    UNUSED;
    ObjString* s;
    if (!argString(args[0], "b16decode", 1, &s)) return false;
    if (s->length % 2) return vm_raise(vm.valueError, "odd-length hex string");
    char* out = (char*)malloc((size_t)s->length / 2 + 1);
    for (int i = 0; i < s->length / 2; i++) {
        int a = hexval(s->chars[2 * i]), b = hexval(s->chars[2 * i + 1]);
        if (a < 0 || b < 0) { free(out); return vm_raise(vm.valueError, "non-hexadecimal digit found"); }
        out[i] = (char)(a * 16 + b);
    }
    ObjString* r = copyString(out, s->length / 2);
    free(out);
    RETURN(OBJ_VAL(r));
}

static ObjModule* initBase64(void) {
    ObjModule* m = makeModule("base64");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    defineNative(g, "b64encode", b_b64encode, 1, 1);
    defineNative(g, "b64decode", b_b64decode, 1, 1);
    defineNative(g, "urlsafe_b64encode", b_urlsafe_b64encode, 1, 1);
    defineNative(g, "urlsafe_b64decode", b_urlsafe_b64decode, 1, 1);
    defineNative(g, "b16encode", b_b16encode, 1, 1);
    defineNative(g, "b16decode", b_b16decode, 1, 1);
    defineNative(g, "encodebytes", b_b64encode, 1, 1);
    defineNative(g, "decodebytes", b_b64decode, 1, 1);
    vm_pop();
    return m;
}

void registerHashing(void) {
    registerNativeModule("hashlib", initHashlib);
    registerNativeModule("base64", initBase64);
}
