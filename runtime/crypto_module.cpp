// crypto: a self-contained, dependency-free cryptography module for Piskra.
//
// Everything here is implemented in pure C++ (no external libraries), so the
// module links cleanly on Linux, macOS, and Windows and needs no system crypto
// package.
//
// Contents:
//   * Encoding:        hexEncode/hexDecode, base64Encode/Decode, base64Url*
//   * Hashes:          md5, sha1, sha224, sha256, sha384, sha512, sha3_256,
//                      sha3_512, blake2b, blake2s, and a unified hash(algo, data)
//   * MAC / KDF:       hmac(algo, key, data), pbkdf2(algo, pw, salt, iters, dk)
//   * Symmetric AES:   aesGcmEncrypt/Decrypt, aesCbcEncrypt/Decrypt,
//                      aesCtrEncrypt/Decrypt (key 16/24/32 -> AES-128/192/256)
//   * Random:          randomBytes, randomInt, uuid4, constantTimeCompare
//   * Streaming:       newHash(algo) -> handle with update/digest/hexdigest
//
// Byte-string convention: hash/encrypt *inputs* are byte strings. For things
// that are naturally written in hex (keys, IVs, nonces, salts, passwords), a
// hex string is auto-detected and decoded; a non-hex string is used as raw
// bytes. Digests and ciphertext are returned as raw bytes unless a hex form is
// explicitly asked for (hexdigest, or the AES functions which return hex).
#include "piskra_dynamic.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

using std::string;

// ----------------------------- low-level helpers ----------------------------

inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint64_t rotr64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
inline uint64_t rol64(uint64_t x, int n) { return (x << n) | (x >> (64 - n)); }

string toHex(const uint8_t *data, size_t len) {
    static const char *h = "0123456789abcdef";
    string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        out.push_back(h[data[i] >> 4]);
        out.push_back(h[data[i] & 0xf]);
    }
    return out;
}

inline string toHex(const string &s) { return toHex((const uint8_t *)s.data(), s.size()); }

bool looksHex(const string &s) {
    if (s.empty() || (s.size() % 2) != 0) return false;
    for (char c : s)
        if (!std::isxdigit((unsigned char)c)) return false;
    return true;
}

string fromHex(const string &s) {
    string out;
    out.reserve(s.size() / 2);
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    };
    for (size_t i = 0; i + 1 < s.size(); i += 2)
        out.push_back((char)((val(s[i]) << 4) | val(s[i + 1])));
    return out;
}

// ------------------------------- base64 -------------------------------------

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

string base64Encode(const string &in, bool url) {
    string out;
    size_t i = 0;
    while (i + 3 <= in.size()) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) | (uint8_t)in[i + 2];
        out.push_back(B64[(v >> 18) & 63]);
        out.push_back(B64[(v >> 12) & 63]);
        out.push_back(B64[(v >> 6) & 63]);
        out.push_back(B64[v & 63]);
        i += 3;
    }
    size_t rem = in.size() - i;
    if (rem == 1) {
        uint32_t v = (uint8_t)in[i] << 16;
        out.push_back(B64[(v >> 18) & 63]);
        out.push_back(B64[(v >> 12) & 63]);
        if (!url) { out.push_back('='); out.push_back('='); }
    } else if (rem == 2) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
        out.push_back(B64[(v >> 18) & 63]);
        out.push_back(B64[(v >> 12) & 63]);
        out.push_back(B64[(v >> 6) & 63]);
        if (!url) out.push_back('=');
    }
    if (url) {
        for (char &c : out) { if (c == '+') c = '-'; else if (c == '/') c = '_'; }
    }
    return out;
}

string base64Decode(const string &in, bool url) {
    auto decodeChar = [url](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || (url && c == '-')) return 62;
        if (c == '/' || (url && c == '_')) return 63;
        return -1;
    };
    string out;
    int acc = 0, bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        int v = decodeChar(c);
        if (v < 0) continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((char)((acc >> bits) & 0xff));
        }
    }
    return out;
}

// ------------------------------- hash core ----------------------------------

// MD5 -----------------------------------------------------------------------
void md5_transform(uint32_t st[4], const uint8_t *blk) {
    static const uint32_t S[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)blk[i*4] | ((uint32_t)blk[i*4+1]<<8) | ((uint32_t)blk[i*4+2]<<16) | ((uint32_t)blk[i*4+3]<<24);
    for (int i = 0; i < 64; i++) {
        uint32_t f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5*i+1)%16; }
        else if (i < 48) { f = b ^ c ^ d; g = (3*i+5)%16; }
        else { f = c ^ (b | ~d); g = (7*i)%16; }
        f = f + a + K[i] + w[g];
        a = d; d = c; c = b; b = b + rotr32(f, 32 - S[i]);
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d;
}

string md5(const string &m) {
    uint32_t st[4] = {0x67452301,0xefcdab89,0x98badcfe,0x10325476};
    string msg = m;
    uint64_t bits = (uint64_t)m.size() * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int j = 0; j < 8; j++) msg.push_back((char)((bits >> (8*j)) & 0xff));
    for (size_t i = 0; i < msg.size(); i += 64) md5_transform(st, (const uint8_t*)msg.data() + i);
    string out(16, 0);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[i*4+j] = (char)((st[i] >> (8*j)) & 0xff);
    return out;
}

// SHA-1 ----------------------------------------------------------------------
string sha1(const string &m) {
    uint32_t h[5] = {0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0};
    string msg = m;
    uint64_t bits = (uint64_t)m.size() * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int j = 0; j < 8; j++) msg.push_back((char)((bits >> (8*(7-j))) & 0xff));
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        const uint8_t *p = (const uint8_t*)msg.data() + off;
        for (int i = 0; i < 16; i++) w[i] = ((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
        for (int i = 16; i < 80; i++) w[i] = ((w[i-3]^w[i-8]^w[i-14]^w[i-16])<<1) | ((w[i-3]^w[i-8]^w[i-14]^w[i-16])>>31);
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f; uint32_t k;
            if (i<20){f=(b&c)|((~b)&d);k=0x5a827999;}
            else if(i<40){f=b^c^d;k=0x6ed9eba1;}
            else if(i<60){f=(b&c)|(b&d)|(c&d);k=0x8f1bbcdc;}
            else{f=b^c^d;k=0xca62c1d6;}
            uint32_t tmp = rotr32(a,27) + f + e + k + w[i];
            e=d;d=c;c=rotr32(b,2);b=a;a=tmp;
        }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;
    }
    string out(20,0);
    for (int i=0;i<5;i++) for(int j=0;j<4;j++) out[i*4+j]=(char)((h[i]>>(24-8*j))&0xff);
    return out;
}

// SHA-256 / SHA-224 ----------------------------------------------------------
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};

void sha256_compress(uint32_t H[8], const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = ((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15],7)^rotr32(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1 = rotr32(w[i-2],17)^rotr32(w[i-2],19)^(w[i-2]>>10);
        w[i] = w[i-16]+s0+w[i-7]+s1;
    }
    uint32_t a=H[0],b=H[1],c=H[2],d=H[3],e=H[4],f=H[5],g=H[6],h=H[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e,6)^rotr32(e,11)^rotr32(e,25);
        uint32_t ch = (e&f)^((~e)&g);
        uint32_t t1 = h+S1+ch+K256[i]+w[i];
        uint32_t S0 = rotr32(a,2)^rotr32(a,13)^rotr32(a,22);
        uint32_t maj = (a&b)^(a&c)^(b&c);
        uint32_t t2 = S0+maj;
        h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    H[0]+=a;H[1]+=b;H[2]+=c;H[3]+=d;H[4]+=e;H[5]+=f;H[6]+=g;H[7]+=h;
}

string sha256family(const string &m, bool sha224) {
    uint32_t H[8];
    if (sha224) { uint32_t i224[8]={0xc1059ed8,0x367cd507,0x3070dd17,0xf70e5939,0xffc00b31,0x68581511,0x64f98fa7,0xbefa4fa4}; memcpy(H,i224,sizeof H); }
    else { uint32_t i256[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}; memcpy(H,i256,sizeof H); }
    string msg = m;
    uint64_t bits = (uint64_t)m.size() * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int j = 0; j < 8; j++) msg.push_back((char)((bits >> (8*(7-j))) & 0xff));
    for (size_t off = 0; off < msg.size(); off += 64) sha256_compress(H, (const uint8_t*)msg.data()+off);
    int n = sha224 ? 28 : 32;
    string out(n,0);
    for (int i=0;i<n/4;i++) for(int j=0;j<4;j++) out[i*4+j]=(char)((H[i]>>(24-8*j))&0xff);
    return out;
}

// SHA-512 / SHA-384 ----------------------------------------------------------
static const uint64_t K512[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL};

void sha512_compress(uint64_t H[8], const uint8_t *p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i]=0;
        for (int j=0;j<8;j++) w[i]=(w[i]<<8)|p[i*8+j];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = rotr64(w[i-15],1)^rotr64(w[i-15],8)^(w[i-15]>>7);
        uint64_t s1 = rotr64(w[i-2],19)^rotr64(w[i-2],61)^(w[i-2]>>6);
        w[i] = w[i-16]+s0+w[i-7]+s1;
    }
    uint64_t a=H[0],b=H[1],c=H[2],d=H[3],e=H[4],f=H[5],g=H[6],h=H[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = rotr64(e,14)^rotr64(e,18)^rotr64(e,41);
        uint64_t ch = (e&f)^((~e)&g);
        uint64_t t1 = h+S1+ch+K512[i]+w[i];
        uint64_t S0 = rotr64(a,28)^rotr64(a,34)^rotr64(a,39);
        uint64_t maj = (a&b)^(a&c)^(b&c);
        uint64_t t2 = S0+maj;
        h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    H[0]+=a;H[1]+=b;H[2]+=c;H[3]+=d;H[4]+=e;H[5]+=f;H[6]+=g;H[7]+=h;
}

string sha512family(const string &m, bool sha384) {
    uint64_t H[8];
    if (sha384) { uint64_t i384[8]={0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL}; memcpy(H,i384,sizeof H); }
    else { uint64_t i512[8]={0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL}; memcpy(H,i512,sizeof H); }
    string msg = m;
    uint64_t bits = (uint64_t)m.size() * 8;
    msg.push_back(0x80);
    while (msg.size() % 128 != 120) msg.push_back(0);
    for (int j = 7; j >= 0; j--) msg.push_back((char)((bits >> (8*j)) & 0xff));
    for (size_t off = 0; off < msg.size(); off += 128) sha512_compress(H, (const uint8_t*)msg.data()+off);
    int n = sha384 ? 48 : 64;
    string out(n,0);
    for (int i=0;i<n/8;i++) for(int j=0;j<8;j++) out[i*8+j]=(char)((H[i]>>(56-8*j))&0xff);
    return out;
}

// SHA-3 (Keccak) -------------------------------------------------------------
static const uint64_t KECCAK_RC[24] = {
    0x0000000000000001ULL,0x0000000000008082ULL,0x800000000000808aULL,0x8000000080008000ULL,
    0x000000000000808bULL,0x0000000080000001ULL,0x8000000080008081ULL,0x8000000000008009ULL,
    0x000000000000008aULL,0x0000000000000088ULL,0x0000000080008009ULL,0x000000008000000aULL,
    0x000000008000808bULL,0x800000000000008bULL,0x8000000000008089ULL,0x8000000000008003ULL,
    0x8000000000008002ULL,0x8000000000000080ULL,0x000000000000800aULL,0x800000008000000aULL,
    0x8000000080008081ULL,0x8000000000008080ULL,0x0000000080000001ULL,0x8000000080008008ULL};
static const int KECCAK_ROTC[24] = {1,3,6,10,15,21,28,36,45,55,2,14,27,41,56,8,25,43,62,18,39,61,20,44};
static const int KECCAK_PILN[24] = {10,7,11,17,18,3,5,16,8,21,24,4,15,23,19,13,12,2,20,14,22,9,6,1};

void keccak_f1600(uint64_t st[25]) {
    for (int r = 0; r < 24; r++) {
        uint64_t bc[5];
        for (int i = 0; i < 5; i++) bc[i] = st[i] ^ st[i+5] ^ st[i+10] ^ st[i+15] ^ st[i+20];
        for (int i = 0; i < 5; i++) {
            uint64_t t = bc[(i+4)%5] ^ rol64(bc[(i+1)%5], 1);
            for (int j = 0; j < 25; j += 5) st[j+i] ^= t;
        }
        uint64_t t = st[1];
        for (int i = 0; i < 24; i++) {
            int j = KECCAK_PILN[i];
            uint64_t tmp = st[j];
            st[j] = rol64(t, KECCAK_ROTC[i]);
            t = tmp;
        }
        for (int j = 0; j < 25; j += 5) {
            uint64_t tmp[5];
            for (int i = 0; i < 5; i++) tmp[i] = st[j+i];
            for (int i = 0; i < 5; i++) st[j+i] ^= (~tmp[(i+1)%5]) & tmp[(i+2)%5];
        }
        st[0] ^= KECCAK_RC[r];
    }
}

string sha3(const string &m, int rate, int outlen) {
    uint64_t st[25];
    std::memset(st, 0, sizeof st);
    string pad;
    pad.push_back(0x06);
    while ((m.size() + pad.size()) % rate != rate - 1) pad.push_back(0);
    pad.push_back(0x80);
    string full = m + pad;
    for (size_t off = 0; off + rate <= full.size(); off += rate) {
        for (int i = 0; i < rate; i++) {
            int lane = i / 8, off8 = i % 8;
            st[lane] ^= (uint64_t)(uint8_t)full[off+i] << (8*off8);
        }
        keccak_f1600(st);
    }
    string out;
    out.reserve(outlen);
    for (int i = 0; i < outlen; i++) {
        int lane = i / 8, off8 = i % 8;
        out.push_back((char)((st[lane] >> (8*off8)) & 0xff));
    }
    return out;
}

// BLAKE2b --------------------------------------------------------------------
static const uint64_t BLAKE2B_IV[8] = {
    0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL};

void blake2b_compress(uint64_t H[8], const uint8_t *M, uint64_t t, bool last) {
    static const uint64_t SIGMA[10][16] = {
        {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15},{14,10,4,8,9,15,13,6,1,12,0,2,11,7,5,3},
        {11,8,12,0,5,2,15,13,10,14,3,6,7,1,9,4},{7,9,3,1,13,12,11,14,2,6,5,10,4,0,15,8},
        {9,0,5,7,2,4,10,15,14,1,11,12,6,8,3,13},{2,12,6,10,0,11,8,3,4,13,7,5,15,14,1,9},
        {12,5,1,15,14,13,4,10,0,7,6,3,9,2,8,11},{13,11,7,14,12,1,3,9,5,0,15,4,8,6,2,10},
        {6,15,14,9,11,3,0,8,12,2,13,7,1,4,10,5},{10,2,8,4,7,6,1,5,15,11,9,14,3,12,13,0}};
    uint64_t v[16];
    for (int i=0;i<8;i++){v[i]=H[i];v[i+8]=BLAKE2B_IV[i];}
    v[12]^=t & 0xffffffff; v[13]^=t>>32;
    if (last) v[14]^=0xffffffffffffffffULL;
    uint64_t m[16];
    for (int i=0;i<16;i++){m[i]=0;for(int j=0;j<8;j++)m[i]|=((uint64_t)M[i*8+j])<<(8*j);}
    int round = 0;
    auto G=[&](int a,int b,int c,int d,int x,int y){
        v[a]=v[a]+v[b]+m[SIGMA[round%10][x]]; v[d]=rotr64(v[d]^v[a],32);
        v[c]=v[c]+v[d]; v[b]=rotr64(v[b]^v[c],24);
        v[a]=v[a]+v[b]+m[SIGMA[round%10][y]]; v[d]=rotr64(v[d]^v[a],16);
        v[c]=v[c]+v[d]; v[b]=rotr64(v[b]^v[c],63);
    };
    for (int r=0;r<12;r++){ t++; round = r;
        G(0,4,8,12,0,1);G(1,5,9,13,2,3);G(2,6,10,14,4,5);G(3,7,11,15,6,7);
        G(0,5,10,15,8,9);G(1,6,11,12,10,11);G(2,7,8,13,12,13);G(3,4,9,14,14,15);
    }
    for (int i=0;i<8;i++) H[i]^=v[i]^v[i+8];
}

string blake2b(const string &m, int outlen) {
    uint64_t H[8];
    for (int i=0;i<8;i++) H[i]=BLAKE2B_IV[i];
    H[0]^=0x01010000ULL | ((uint64_t)outlen);
    uint64_t t = 0;
    string buf = m;
    size_t off = 0;
    while (off + 128 <= buf.size()) {
        blake2b_compress(H, (const uint8_t*)buf.data()+off, t + 128, false);
        t += 128; off += 128;
    }
    string last((buf.size() - off) > 0 ? (string((const char*)buf.data()+off, buf.size()-off)) : string());
    while (last.size() < 128) last.push_back(0);
    blake2b_compress(H, (const uint8_t*)last.data(), t + (buf.size()-off), true);
    string out; out.reserve(outlen);
    for (int i=0;i<outlen;i++) out.push_back((char)(H[i/8] >> (8*(i%8))));
    return out;
}

// BLAKE2s --------------------------------------------------------------------
static const uint32_t BLAKE2S_IV[8] = {
    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};

void blake2s_compress(uint32_t H[8], const uint8_t *M, uint32_t t, bool last) {
    static const uint8_t SIGMA[10][16] = {
        {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15},{14,10,4,8,9,15,13,6,1,12,0,2,11,7,5,3},
        {11,8,12,0,5,2,15,13,10,14,3,6,7,1,9,4},{7,9,3,1,13,12,11,14,2,6,5,10,4,0,15,8},
        {9,0,5,7,2,4,10,15,14,1,11,12,6,8,3,13},{2,12,6,10,0,11,8,3,4,13,7,5,15,14,1,9},
        {12,5,1,15,14,13,4,10,0,7,6,3,9,2,8,11},{13,11,7,14,12,1,3,9,5,0,15,4,8,6,2,10},
        {6,15,14,9,11,3,0,8,12,2,13,7,1,4,10,5},{10,2,8,4,7,6,1,5,15,11,9,14,3,12,13,0}};
    uint32_t v[16]; uint32_t m[16];
    for (int i=0;i<8;i++){v[i]=H[i];v[i+8]=BLAKE2S_IV[i];}
    v[12]^=t; v[13]^=0; if (last) v[14]^=0xffffffff;
    for (int i=0;i<16;i++){m[i]=0;for(int j=0;j<4;j++)m[i]|=((uint32_t)M[i*4+j])<<(8*j);}
    int round = 0;
    auto G=[&](int a,int b,int c,int d,int x,int y){
        uint32_t s0=(v[a]+v[b]+m[SIGMA[round%10][x]]);
        v[d]=rotr32(v[d]^s0,16); v[c]+=v[d]; v[b]=rotr32(v[b]^v[c],12);
        v[a]=s0+v[b]+m[SIGMA[round%10][y]]; v[d]=rotr32(v[d]^v[a],8); v[c]+=v[d]; v[b]=rotr32(v[b]^v[c],7);
    };
    for (int r=0;r<10;r++){ t++; round = r;
        G(0,4,8,12,0,1);G(1,5,9,13,2,3);G(2,6,10,14,4,5);G(3,7,11,15,6,7);
        G(0,5,10,15,8,9);G(1,6,11,12,10,11);G(2,7,8,13,12,13);G(3,4,9,14,14,15);
    }
    for (int i=0;i<8;i++) H[i]^=v[i]^v[i+8];
}

string blake2s(const string &m, int outlen) {
    uint32_t H[8];
    for (int i=0;i<8;i++) H[i]=BLAKE2S_IV[i];
    H[0]^=0x01010000 | (uint32_t)outlen;
    uint32_t t = 0;
    string buf = m;
    size_t off = 0;
    while (off + 64 <= buf.size()) {
        blake2s_compress(H, (const uint8_t*)buf.data()+off, t + 64, false);
        t += 64; off += 64;
    }
    string last((buf.size() - off) > 0 ? string((const char*)buf.data()+off, buf.size()-off) : string());
    while (last.size() < 64) last.push_back(0);
    blake2s_compress(H, (const uint8_t*)last.data(), t + (uint32_t)(buf.size()-off), true);
    string out; out.reserve(outlen);
    for (int i=0;i<outlen;i++) out.push_back((char)(H[i/4] >> (8*(i%4))));
    return out;
}

// ------------------------------ algorithm table ------------------------------

enum class Algo { MD5, SHA1, SHA224, SHA256, SHA384, SHA512, SHA3_256, SHA3_512, BLAKE2B, BLAKE2S };

bool algoByName(const string &name, Algo &out) {
    if (name == "md5") out = Algo::MD5;
    else if (name == "sha1") out = Algo::SHA1;
    else if (name == "sha224") out = Algo::SHA224;
    else if (name == "sha256") out = Algo::SHA256;
    else if (name == "sha384") out = Algo::SHA384;
    else if (name == "sha512") out = Algo::SHA512;
    else if (name == "sha3-256" || name == "sha3_256") out = Algo::SHA3_256;
    else if (name == "sha3-512" || name == "sha3_512") out = Algo::SHA3_512;
    else if (name == "blake2b") out = Algo::BLAKE2B;
    else if (name == "blake2s") out = Algo::BLAKE2S;
    else return false;
    return true;
}

int algoBlockSize(Algo a) {
    switch (a) {
        case Algo::MD5: return 64;
        case Algo::SHA1: return 64;
        case Algo::SHA224: return 64;
        case Algo::SHA256: return 64;
        case Algo::SHA384: return 128;
        case Algo::SHA512: return 128;
        case Algo::SHA3_256: return 136;
        case Algo::SHA3_512: return 72;
        case Algo::BLAKE2B: return 128;
        case Algo::BLAKE2S: return 64;
    }
    return 64;
}

string hashAlgo(Algo a, const string &m) {
    switch (a) {
        case Algo::MD5: return md5(m);
        case Algo::SHA1: return sha1(m);
        case Algo::SHA224: return sha256family(m, true);
        case Algo::SHA256: return sha256family(m, false);
        case Algo::SHA384: return sha512family(m, true);
        case Algo::SHA512: return sha512family(m, false);
        case Algo::SHA3_256: return sha3(m, 136, 32);
        case Algo::SHA3_512: return sha3(m, 72, 64);
        case Algo::BLAKE2B: return blake2b(m, 64);
        case Algo::BLAKE2S: return blake2s(m, 32);
    }
    return string();
}

// -------------------------------- HMAC --------------------------------------

string hmac(Algo a, const string &key, const string &data) {
    int B = algoBlockSize(a);
    string k = key;
    if (k.size() > (size_t)B) k = hashAlgo(a, k);
    k.resize(B, 0);
    string ipad(B, 0x36), opad(B, 0x5c);
    for (size_t i = 0; i < (size_t)B; i++) { ipad[i]^=k[i]; opad[i]^=k[i]; }
    string inner = hashAlgo(a, ipad + data);
    return hashAlgo(a, opad + inner);
}

// -------------------------------- PBKDF2 ------------------------------------

string pbkdf2(Algo a, const string &pw, const string &salt, int iterations, int dklen) {
    int hlen = (a == Algo::SHA384 || a == Algo::SHA512) ? 64
             : (a == Algo::SHA3_512) ? 64
             : (a == Algo::SHA3_256) ? 32
             : (a == Algo ::BLAKE2B) ? 64
             : (a == Algo::BLAKE2S) ? 32
             : (a == Algo::SHA224) ? 28
             : (a == Algo::SHA256) ? 32
             : (a == Algo::SHA1) ? 20 : 16;
    if (dklen <= 0) dklen = hlen;
    string out;
    int blocks = (dklen + hlen - 1) / hlen;
    for (int block = 1; block <= blocks; block++) {
        // proper T = U1 ^ U2 ^ ...
        string saltBlock = salt;
        saltBlock.push_back((char)((block>>24)&0xff));
        saltBlock.push_back((char)((block>>16)&0xff));
        saltBlock.push_back((char)((block>>8)&0xff));
        saltBlock.push_back((char)(block&0xff));
        string T = hmac(a, pw, saltBlock);
        string prev = T;
        for (int i = 1; i < iterations; i++) {
            prev = hmac(a, pw, prev);
            for (size_t j = 0; j < T.size(); j++) T[j]^=prev[j];
        }
        out += T;
    }
    out.resize(dklen);
    return out;
}

// --------------------------------- AES --------------------------------------

static const uint8_t AES_SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
static const uint8_t AES_INV_SBOX[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d};

inline uint8_t gfMul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        uint8_t hi = a & 0x80;
        a = (uint8_t)(a << 1);
        if (hi) a ^= 0x1b;
        b = (uint8_t)(b >> 1);
    }
    return p;
}

inline uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }

void aesKeyExpansion(const uint8_t *key, int Nk, std::vector<uint8_t> &w) {
    int Nr = Nk + 6;
    w.resize(4 * 4 * (Nr + 1));
    for (int i = 0; i < Nk * 4; i++) w[i] = key[i];
    uint8_t rcon = 1;
    for (int i = Nk; i < 4 * (Nr + 1); i++) {
        uint8_t temp[4];
        temp[0] = w[(i-1)*4+0]; temp[1] = w[(i-1)*4+1]; temp[2] = w[(i-1)*4+2]; temp[3] = w[(i-1)*4+3];
        if (i % Nk == 0) {
            uint8_t t = temp[0]; temp[0] = temp[1]; temp[1] = temp[2]; temp[2] = temp[3]; temp[3] = t;
            temp[0] = AES_SBOX[temp[0]]; temp[1] = AES_SBOX[temp[1]];
            temp[2] = AES_SBOX[temp[2]]; temp[3] = AES_SBOX[temp[3]];
            temp[0] ^= rcon; rcon = xtime(rcon);
        } else if (Nk > 6 && i % Nk == 4) {
            temp[0] = AES_SBOX[temp[0]]; temp[1] = AES_SBOX[temp[1]];
            temp[2] = AES_SBOX[temp[2]]; temp[3] = AES_SBOX[temp[3]];
        }
        w[i*4+0] = w[(i-Nk)*4+0] ^ temp[0];
        w[i*4+1] = w[(i-Nk)*4+1] ^ temp[1];
        w[i*4+2] = w[(i-Nk)*4+2] ^ temp[2];
        w[i*4+3] = w[(i-Nk)*4+3] ^ temp[3];
    }
}

void aesAddRoundKey(uint8_t *s, const std::vector<uint8_t> &w, int r) {
    for (int c = 0; c < 4; c++)
        for (int rrow = 0; rrow < 4; rrow++)
            s[rrow + 4*c] ^= w[(r*4+c)*4 + rrow];
}

void aesSubBytes(uint8_t *s) { for (int i = 0; i < 16; i++) s[i] = AES_SBOX[s[i]]; }
void aesInvSubBytes(uint8_t *s) { for (int i = 0; i < 16; i++) s[i] = AES_INV_SBOX[s[i]]; }

void aesShiftRows(uint8_t *s) {
    uint8_t t;
    t=s[1];s[1]=s[5];s[5]=s[9];s[9]=s[13];s[13]=t;
    t=s[2];s[2]=s[10];s[10]=t;t=s[6];s[6]=s[14];s[14]=t;
    t=s[3];s[3]=s[15];s[15]=s[11];s[11]=s[7];s[7]=t;
}
void aesInvShiftRows(uint8_t *s) {
    uint8_t t;
    t=s[1];s[1]=s[13];s[13]=s[9];s[9]=s[5];s[5]=t;
    t=s[2];s[2]=s[10];s[10]=t;t=s[6];s[6]=s[14];s[14]=t;
    t=s[3];s[3]=s[7];s[7]=s[11];s[11]=s[15];s[15]=t;
}

void aesMixColumns(uint8_t *s) {
    for (int c = 0; c < 4; c++) {
        uint8_t a0=s[c*4+0],a1=s[c*4+1],a2=s[c*4+2],a3=s[c*4+3];
        s[c*4+0]=gfMul(a0,2)^gfMul(a1,3)^a2^a3;
        s[c*4+1]=a0^gfMul(a1,2)^gfMul(a2,3)^a3;
        s[c*4+2]=a0^a1^gfMul(a2,2)^gfMul(a3,3);
        s[c*4+3]=gfMul(a0,3)^a1^a2^gfMul(a3,2);
    }
}
void aesInvMixColumns(uint8_t *s) {
    for (int c = 0; c < 4; c++) {
        uint8_t a0=s[c*4+0],a1=s[c*4+1],a2=s[c*4+2],a3=s[c*4+3];
        s[c*4+0]=gfMul(a0,14)^gfMul(a1,11)^gfMul(a2,13)^gfMul(a3,9);
        s[c*4+1]=gfMul(a0,9)^gfMul(a1,14)^gfMul(a2,11)^gfMul(a3,13);
        s[c*4+2]=gfMul(a0,13)^gfMul(a1,9)^gfMul(a2,14)^gfMul(a3,11);
        s[c*4+3]=gfMul(a0,11)^gfMul(a1,13)^gfMul(a2,9)^gfMul(a3,14);
    }
}

void aesEncryptBlock(const uint8_t *in, uint8_t *out, const std::vector<uint8_t> &w, int Nr) {
    uint8_t s[16];
    for (int i=0;i<16;i++) s[i]=in[i];
    aesAddRoundKey(s, w, 0);
    for (int r = 1; r < Nr; r++) {
        aesSubBytes(s); aesShiftRows(s); aesMixColumns(s); aesAddRoundKey(s, w, r);
    }
    aesSubBytes(s); aesShiftRows(s); aesAddRoundKey(s, w, Nr);
    for (int i=0;i<16;i++) out[i]=s[i];
}

void aesDecryptBlock(const uint8_t *in, uint8_t *out, const std::vector<uint8_t> &w, int Nr) {
    uint8_t s[16];
    for (int i=0;i<16;i++) s[i]=in[i];
    aesAddRoundKey(s, w, Nr);
    for (int r = Nr-1; r >= 1; r--) {
        aesInvShiftRows(s); aesInvSubBytes(s); aesAddRoundKey(s, w, r); aesInvMixColumns(s);
    }
    aesInvShiftRows(s); aesInvSubBytes(s); aesAddRoundKey(s, w, 0);
    for (int i=0;i<16;i++) out[i]=s[i];
}

void aesSetup(const string &key, int &Nk, int &Nr, std::vector<uint8_t> &w) {
    Nk = (int)key.size() / 4;
    if (Nk != 4 && Nk != 6 && Nk != 8) p_raise(P_ERR_TYPE, "crypto: AES key must be 16, 24, or 32 bytes");
    Nr = Nk + 6;
    aesKeyExpansion((const uint8_t*)key.data(), Nk, w);
}

string aesCtr(const string &key, const string &iv, const string &data, bool /*unused*/) {
    int Nk, Nr; std::vector<uint8_t> w; aesSetup(key, Nk, Nr, w);
    if (iv.size() != 16) p_raise(P_ERR_TYPE, "crypto: AES CTR needs a 16-byte IV");
    string out = data;
    uint8_t ctr[16]; memcpy(ctr, iv.data(), 16);
    size_t off = 0;
    while (off < data.size()) {
        uint8_t ks[16]; aesEncryptBlock(ctr, ks, w, Nr);
        size_t n = std::min((size_t)16, data.size()-off);
        for (size_t i=0;i<n;i++) out[off+i] = (char)(data[off+i] ^ ks[i]);
        // increment last 4 bytes (big-endian)
        for (int i=15;i>=12;i--){ if(++ctr[i]) break; }
        off += n;
    }
    return out;
}

string pkcs7Pad(const string &in, int block) {
    int pad = block - (in.size() % block);
    if (pad == 0) pad = block;
    string out = in;
    out.append(pad, (char)pad);
    return out;
}
string pkcs7Unpad(const string &in) {
    if (in.empty()) return in;
    int pad = (uint8_t)in.back();
    if (pad < 1 || pad > 16 || (int)pad > (int)in.size()) return in;
    return in.substr(0, in.size()-pad);
}

string aesCbcEncrypt(const string &key, const string &iv, const string &data) {
    int Nk, Nr; std::vector<uint8_t> w; aesSetup(key, Nk, Nr, w);
    if (iv.size() != 16) p_raise(P_ERR_TYPE, "crypto: AES CBC needs a 16-byte IV");
    string padded = pkcs7Pad(data, 16);
    string out(padded.size(), 0);
    uint8_t chain[16]; memcpy(chain, iv.data(), 16);
    for (size_t off=0; off<padded.size(); off+=16) {
        uint8_t blk[16];
        for (int i=0;i<16;i++) blk[i] = (uint8_t)padded[off+i] ^ chain[i];
        uint8_t enc[16]; aesEncryptBlock(blk, enc, w, Nr);
        memcpy(chain, enc, 16);
        memcpy(&out[off], enc, 16);
    }
    return out;
}

string aesCbcDecrypt(const string &key, const string &iv, const string &data) {
    int Nk, Nr; std::vector<uint8_t> w; aesSetup(key, Nk, Nr, w);
    if (iv.size() != 16) p_raise(P_ERR_TYPE, "crypto: AES CBC needs a 16-byte IV");
    if (data.size() % 16 != 0) p_raise(P_ERR_TYPE, "crypto: AES CBC ciphertext length must be a multiple of 16");
    string out(data.size(), 0);
    uint8_t chain[16]; memcpy(chain, iv.data(), 16);
    for (size_t off=0; off<data.size(); off+=16) {
        uint8_t dec[16]; aesDecryptBlock((const uint8_t*)data.data()+off, dec, w, Nr);
        for (int i=0;i<16;i++) out[off+i] = (char)(dec[i] ^ chain[i]);
        memcpy(chain, data.data()+off, 16);
    }
    return pkcs7Unpad(out);
}

// GCM: GHASH + AES-CTR -------------------------------------------------------
void gfMult(const uint8_t a[16], const uint8_t b[16], uint8_t out[16]) {
    uint8_t z[16] = {0}; uint8_t v[16]; memcpy(v, a, 16);
    for (int i = 0; i < 128; i++) {
        int byte = i / 8, bit = 7 - (i % 8);
        if ((b[byte] >> bit) & 1) for (int j=0;j<16;j++) z[j]^=v[j];
        int lsb = v[15] & 1;
        for (int j=15;j>0;j--) v[j] = (uint8_t)((v[j]>>1) | ((v[j-1]&1)<<7));
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xe1;
    }
    memcpy(out, z, 16);
}

void ghash(const uint8_t H[16], const uint8_t *data, size_t len, uint8_t Y[16]) {
    std::memset(Y, 0, 16);
    uint8_t tmp[16];
    for (size_t off = 0; off + 16 <= len; off += 16) {
        for (int i=0;i<16;i++) tmp[i] = (uint8_t)(Y[i] ^ data[off+i]);
        gfMult(tmp, H, Y);
    }
}

void inc32(uint8_t x[16]) { for (int i=15;i>=12;i--){ if(++x[i]) break; } }

// SP 800-38D: the AAD bit length occupies the first 64 bits and the
// ciphertext (or IV, for J0) bit length the last 64, both big-endian.
void gcmLengths(uint8_t block[16], size_t first, size_t second) {
    if (first > (std::numeric_limits<uint64_t>::max() / 8) ||
        second > (std::numeric_limits<uint64_t>::max() / 8))
        p_raise(P_ERR_TYPE, "crypto: AES GCM data too large");
    uint64_t a = (uint64_t)first * 8, b = (uint64_t)second * 8;
    for (int i = 0; i < 8; ++i) {
        block[7-i] = (uint8_t)(a >> (8*i));
        block[15-i] = (uint8_t)(b >> (8*i));
    }
}

void gcmJ0(const uint8_t H[16], const string &iv, uint8_t J0[16]) {
    if (iv.empty()) p_raise(P_ERR_TYPE, "crypto: AES GCM nonce must not be empty");
    if (iv.size() == 12) {
        std::memcpy(J0, iv.data(), 12); J0[12] = J0[13] = J0[14] = 0; J0[15] = 1;
        return;
    }
    string p = iv;
    while (p.size() % 16) p.push_back(0);
    uint8_t lengths[16] = {0};
    gcmLengths(lengths, 0, iv.size());
    p.append((const char *)lengths, 16);
    ghash(H, (const uint8_t*)p.data(), p.size(), J0);
}

void gcmTag(const std::vector<uint8_t> &w, int Nr, const uint8_t H[16],
            const uint8_t J0[16], const string &ct, const string &aad, uint8_t tag[16]) {
    string gbuf = aad;
    while (gbuf.size() % 16) gbuf.push_back(0);
    gbuf += ct;
    while (gbuf.size() % 16) gbuf.push_back(0);
    uint8_t lengths[16] = {0};
    gcmLengths(lengths, aad.size(), ct.size());
    gbuf.append((const char*)lengths, 16);
    uint8_t S[16], EJ0[16];
    ghash(H, (const uint8_t*)gbuf.data(), gbuf.size(), S);
    aesEncryptBlock(J0, EJ0, w, Nr);
    for (int i = 0; i < 16; ++i) tag[i] = S[i] ^ EJ0[i];
}

void aesGcmEncrypt(const string &key, const string &iv, const string &pt, const string &aad,
                   string &ct, string &tag) {
    int Nk, Nr; std::vector<uint8_t> w; aesSetup(key, Nk, Nr, w);
    uint8_t H[16]; std::memset(H,0,16); aesEncryptBlock(H, H, w, Nr);
    uint8_t J0[16] = {0};
    gcmJ0(H, iv, J0);
    // ciphertext via CTR starting at inc32(J0)
    uint8_t ctr[16]; memcpy(ctr, J0, 16); inc32(ctr);
    ct = pt;
    size_t off = 0;
    while (off < pt.size()) {
        uint8_t ks[16]; aesEncryptBlock(ctr, ks, w, Nr);
        size_t n = std::min((size_t)16, pt.size()-off);
        for (size_t i=0;i<n;i++) ct[off+i] = (char)(pt[off+i] ^ ks[i]);
        inc32(ctr); off += n;
    }
    uint8_t rawTag[16];
    gcmTag(w, Nr, H, J0, ct, aad, rawTag);
    tag.assign((const char *)rawTag, 16);
}

bool aesGcmDecrypt(const string &key, const string &iv, const string &ct, const string &aad,
                   const string &tag, string &pt) {
    int Nk, Nr; std::vector<uint8_t> w; aesSetup(key, Nk, Nr, w);
    if (tag.size() != 16) return false;
    uint8_t H[16]; std::memset(H,0,16); aesEncryptBlock(H, H, w, Nr);
    uint8_t J0[16] = {0};
    gcmJ0(H, iv, J0);
    uint8_t expected[16];
    gcmTag(w, Nr, H, J0, ct, aad, expected);
    volatile uint8_t diff = 0;
    for (int i=0;i<16;i++) diff |= (expected[i] ^ (uint8_t)tag[i]);
    if (diff) return false;
    // decrypt
    uint8_t ctr[16]; memcpy(ctr, J0, 16); inc32(ctr);
    pt = ct;
    size_t off = 0;
    while (off < ct.size()) {
        uint8_t ks[16]; aesEncryptBlock(ctr, ks, w, Nr);
        size_t n = std::min((size_t)16, ct.size()-off);
        for (size_t i=0;i<n;i++) pt[off+i] = (char)(ct[off+i] ^ ks[i]);
        inc32(ctr); off += n;
    }
    return true;
}

// ------------------------------- random -------------------------------------

#if defined(_WIN32)
void fillRandom(uint8_t *buf, size_t n) {
    while (n) {
        ULONG chunk = (ULONG)std::min(n, (size_t)std::numeric_limits<ULONG>::max());
        if (BCryptGenRandom(nullptr, buf, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            p_raise(P_ERR_IO, "crypto: secure random generator failed");
        buf += chunk; n -= chunk;
    }
}
#else
void fillRandom(uint8_t *buf, size_t n) {
    if (!n) return;
    int fd;
    do { fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
    if (fd < 0) p_raise(P_ERR_IO, "crypto: secure random generator unavailable");
    size_t got = 0;
    bool failed = false;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { failed = true; break; }
        got += (size_t)r;
    }
    close(fd);
    if (failed) p_raise(P_ERR_IO, "crypto: secure random generator failed");
}
#endif

string randomBytes(size_t n) {
    string out(n, 0);
    fillRandom((uint8_t*)out.data(), n);
    return out;
}

// ----------------------------- Piskra glue -----------------------------------

inline bool strArg(PValue **a, int64_t n, int64_t i, string &out) {
    if (i >= n) return false;
    PValue *v = p_deref(a[i]);
    if (!v || tagof(v) != V_STRING) return false;
    out.assign(v->as.string.data, (size_t)v->as.string.len);
    return true;
}

// raw bytes (no hex interpretation)
bool getRaw(PValue **a, int64_t n, int64_t i, string &out) { return strArg(a, n, i, out); }

// hex-if-possible bytes (keys/iv/salt/etc.)
bool getKey(PValue **a, int64_t n, int64_t i, string &out) {
    string s;
    if (!strArg(a, n, i, s)) return false;
    if (looksHex(s)) out = fromHex(s);
    else out = s;
    return true;
}

inline PValue *strOut(const string &s) { return p_string_len(s.data(), (int64_t)s.size()); }

bool getInt(PValue **a, int64_t n, int64_t i, long long &out) {
    if (i >= n) return false;
    PValue *v = p_deref(a[i]);
    if (!v || !p_is_int(v)) return false;
    out = p_as_int(v);
    return true;
}

// ----------------------- streaming hash handle registry ---------------------

PValue *biHashUpdate(PEnv *env, int64_t n, PValue **a);
PValue *biHashDigest(PEnv *env, int64_t n, PValue **a);
PValue *biHashHex(PEnv *env, int64_t n, PValue **a);

struct HashHandle { Algo algo; string buf; };
std::mutex g_hashMutex;
std::map<long long, HashHandle> g_hashHandles;
long long g_hashNextId = 1;

PValue *biNewHash(PEnv *, int64_t n, PValue **a) {
    string name;
    if (!strArg(a, n, 0, name)) p_raise(P_ERR_TYPE, "crypto.newHash: expects an algorithm name");
    Algo algo;
    if (!algoByName(name, algo)) p_raise(P_ERR_TYPE, ("crypto: unknown hash algorithm '" + name + "'").c_str());
    long long id;
    {
        std::lock_guard<std::mutex> l(g_hashMutex);
        id = g_hashNextId++;
        g_hashHandles[id] = HashHandle{algo, string()};
    }
    PValue *m = p_map();
    PEnv *env = p_env_new(nullptr);
    p_env_define(env, "state", p_int(id));
    p_index_set_string(m, "update", p_function(biHashUpdate, env, "", 1, 0, 0));
    p_index_set_string(m, "hexupdate", p_function(biHashUpdate, env, "", 1, 0, 0));
    p_index_set_string(m, "digest", p_function(biHashDigest, env, "", 0, 0, 0));
    p_index_set_string(m, "hexdigest", p_function(biHashHex, env, "", 0, 0, 0));
    return m;
}
PValue *biHashUpdate(PEnv *env, int64_t n, PValue **a) {
    PValue *sv = p_deref(p_env_get(env, "state"));
    long long id = p_as_int(sv);
    string data;
    if (!getRaw(a, n, 0, data)) p_raise(P_ERR_TYPE, "hash.update: expects data");
    bool found;
    {
        std::lock_guard<std::mutex> l(g_hashMutex);
        auto it = g_hashHandles.find(id);
        found = it != g_hashHandles.end();
        if (found) it->second.buf += data;
    }
    if (!found) p_raise(P_ERR_TYPE, "hash: stale handle");
    return p_nil();
}
bool takeHash(long long id, Algo &al, string &buf) {
    std::lock_guard<std::mutex> l(g_hashMutex);
    auto it = g_hashHandles.find(id);
    if (it == g_hashHandles.end()) return false;
    al = it->second.algo; buf = std::move(it->second.buf);
    g_hashHandles.erase(it);
    return true;
}
PValue *biHashDigest(PEnv *env, int64_t, PValue **) {
    PValue *sv = p_deref(p_env_get(env, "state"));
    long long id = p_as_int(sv);
    Algo al; string buf;
    if (!takeHash(id, al, buf)) p_raise(P_ERR_TYPE, "hash: stale handle");
    return strOut(hashAlgo(al, buf));
}
PValue *biHashHex(PEnv *env, int64_t, PValue **) {
    PValue *sv = p_deref(p_env_get(env, "state"));
    long long id = p_as_int(sv);
    Algo al; string buf;
    if (!takeHash(id, al, buf)) p_raise(P_ERR_TYPE, "hash: stale handle");
    return strOut(toHex(hashAlgo(al, buf)));
}

// ----------------------------- Piskra functions -----------------------------

PValue *biHexEncode(PEnv *, int64_t n, PValue **a) {
    string s; if (!getRaw(a, n, 0, s)) p_raise(P_ERR_TYPE, "crypto.hexEncode: expects data");
    return strOut(toHex(s));
}
PValue *biHexDecode(PEnv *, int64_t n, PValue **a) {
    string s; if (!getRaw(a, n, 0, s)) p_raise(P_ERR_TYPE, "crypto.hexDecode: expects hex");
    if (!looksHex(s)) p_raise(P_ERR_TYPE, "crypto.hexDecode: not valid hex");
    return strOut(fromHex(s));
}
PValue *biB64Encode(PEnv *, int64_t n, PValue **a) {
    string s; if (!getRaw(a, n, 0, s)) p_raise(P_ERR_TYPE, "crypto.base64Encode: expects data");
    bool url = false; if (n>1){string f; if(strArg(a,n,1,f) && f=="url") url=true;}
    return strOut(base64Encode(s, url));
}
PValue *biB64Decode(PEnv *, int64_t n, PValue **a) {
    string s; if (!getRaw(a, n, 0, s)) p_raise(P_ERR_TYPE, "crypto.base64Decode: expects base64");
    bool url = false; if (n>1){string f; if(strArg(a,n,1,f) && f=="url") url=true;}
    return strOut(base64Decode(s, url));
}
PValue *biB64UrlEncode(PEnv *, int64_t n, PValue **a) {
    string s; if (!getRaw(a, n, 0, s)) p_raise(P_ERR_TYPE, "crypto.base64UrlEncode: expects data");
    return strOut(base64Encode(s, true));
}
PValue *biB64UrlDecode(PEnv *, int64_t n, PValue **a) {
    string s; if (!getRaw(a, n, 0, s)) p_raise(P_ERR_TYPE, "crypto.base64UrlDecode: expects base64url");
    return strOut(base64Decode(s, true));
}

PValue *biHash(PEnv *, int64_t n, PValue **a) {
    string name, data;
    if (!strArg(a, n, 0, name)) p_raise(P_ERR_TYPE, "crypto.hash: expects (algo, data)");
    if (!getRaw(a, n, 1, data)) p_raise(P_ERR_TYPE, "crypto.hash: expects (algo, data)");
    Algo al; if (!algoByName(name, al)) p_raise(P_ERR_TYPE, ("crypto: unknown hash algorithm '" + name + "'").c_str());
    return strOut(toHex(hashAlgo(al, data)));
}

#define DEF_HASH(fn, algo) \
PValue *fn(PEnv *, int64_t n, PValue **a) { \
    string data; if (!getRaw(a, n, 0, data)) p_raise(P_ERR_TYPE, "crypto." #fn ": expects data"); \
    return strOut(toHex(hashAlgo(algo, data))); \
}
DEF_HASH(biMd5, Algo::MD5)
DEF_HASH(biSha1, Algo::SHA1)
DEF_HASH(biSha224, Algo::SHA224)
DEF_HASH(biSha256, Algo::SHA256)
DEF_HASH(biSha384, Algo::SHA384)
DEF_HASH(biSha512, Algo::SHA512)
DEF_HASH(biSha3_256, Algo::SHA3_256)
DEF_HASH(biSha3_512, Algo::SHA3_512)
DEF_HASH(biBlake2b, Algo::BLAKE2B)
DEF_HASH(biBlake2s, Algo::BLAKE2S)

PValue *biHmac(PEnv *, int64_t n, PValue **a) {
    string name, key, data;
    if (!strArg(a, n, 0, name)) p_raise(P_ERR_TYPE, "crypto.hmac: expects (algo, key, data)");
    if (!getKey(a, n, 1, key)) p_raise(P_ERR_TYPE, "crypto.hmac: key must be a string");
    if (!getRaw(a, n, 2, data)) p_raise(P_ERR_TYPE, "crypto.hmac: expects (algo, key, data)");
    Algo al; if (!algoByName(name, al)) p_raise(P_ERR_TYPE, ("crypto: unknown hash algorithm '" + name + "'").c_str());
    return strOut(toHex(hmac(al, key, data)));
}

PValue *biPbkdf2(PEnv *, int64_t n, PValue **a) {
    string name, pw, salt;
    if (!strArg(a, n, 0, name)) p_raise(P_ERR_TYPE, "crypto.pbkdf2: expects (algo, password, salt, iterations[, dklen])");
    if (!getKey(a, n, 1, pw)) p_raise(P_ERR_TYPE, "crypto.pbkdf2: password must be a string");
    if (!getKey(a, n, 2, salt)) p_raise(P_ERR_TYPE, "crypto.pbkdf2: salt must be a string");
    long long iters = 1000, dk = 0;
    if (!getInt(a, n, 3, iters)) p_raise(P_ERR_TYPE, "crypto.pbkdf2: iterations must be an integer");
    getInt(a, n, 4, dk);
    if (iters <= 0) p_raise(P_ERR_TYPE, "crypto.pbkdf2: iterations must be positive");
    Algo al; if (!algoByName(name, al)) p_raise(P_ERR_TYPE, ("crypto: unknown hash algorithm '" + name + "'").c_str());
    return strOut(toHex(pbkdf2(al, pw, salt, (int)iters, (int)dk)));
}

PValue *biAesGcmEncrypt(PEnv *, int64_t n, PValue **a) {
    string key, pt, iv, aad;
    if (!getKey(a, n, 0, key)) p_raise(P_ERR_TYPE, "crypto.aesGcmEncrypt: key must be a string");
    if (!getRaw(a, n, 1, pt)) p_raise(P_ERR_TYPE, "crypto.aesGcmEncrypt: expects (key, plaintext[, nonce][, aad])");
    if (n <= 2) iv = randomBytes(12);
    else if (!getKey(a, n, 2, iv)) p_raise(P_ERR_TYPE, "crypto.aesGcmEncrypt: nonce must be a string");
    aad.clear(); if (n > 3) getRaw(a, n, 3, aad);
    string ct, tag;
    aesGcmEncrypt(key, iv, pt, aad, ct, tag);
    PValue *m = p_map();
    p_index_set_string(m, "ciphertext", strOut(toHex(ct)));
    p_index_set_string(m, "tag", strOut(toHex(tag)));
    p_index_set_string(m, "nonce", strOut(toHex(iv)));
    return m;
}

PValue *biAesGcmDecrypt(PEnv *, int64_t n, PValue **a) {
    string key, ct, tag, iv, aad;
    if (!getKey(a, n, 0, key)) p_raise(P_ERR_TYPE, "crypto.aesGcmDecrypt: key must be a string");
    if (!getKey(a, n, 1, ct)) p_raise(P_ERR_TYPE, "crypto.aesGcmDecrypt: ciphertext must be a string");
    if (!getKey(a, n, 2, tag)) p_raise(P_ERR_TYPE, "crypto.aesGcmDecrypt: tag must be a string");
    if (!getKey(a, n, 3, iv)) iv = "";
    aad.clear(); if (n > 4) getRaw(a, n, 4, aad);
    if (iv.empty()) p_raise(P_ERR_TYPE, "crypto.aesGcmDecrypt: nonce required");
    string pt;
    if (!aesGcmDecrypt(key, iv, ct, aad, tag, pt))
        p_raise(P_ERR_TYPE, "crypto.aesGcmDecrypt: authentication failed (bad key/tag)");
    return strOut(pt);
}

PValue *biAesCbcEncrypt(PEnv *, int64_t n, PValue **a) {
    string key, pt, iv;
    if (!getKey(a, n, 0, key)) p_raise(P_ERR_TYPE, "crypto.aesCbcEncrypt: key must be a string");
    if (!getRaw(a, n, 1, pt)) p_raise(P_ERR_TYPE, "crypto.aesCbcEncrypt: expects (key, plaintext[, iv])");
    if (n <= 2) iv = randomBytes(16);
    else if (!getKey(a, n, 2, iv)) p_raise(P_ERR_TYPE, "crypto.aesCbcEncrypt: iv must be a string");
    return strOut(toHex(aesCbcEncrypt(key, iv, pt)));
}
PValue *biAesCbcDecrypt(PEnv *, int64_t n, PValue **a) {
    string key, ct, iv;
    if (!getKey(a, n, 0, key)) p_raise(P_ERR_TYPE, "crypto.aesCbcDecrypt: key must be a string");
    if (!getKey(a, n, 1, ct)) p_raise(P_ERR_TYPE, "crypto.aesCbcDecrypt: ciphertext must be a string");
    if (!getKey(a, n, 2, iv)) p_raise(P_ERR_TYPE, "crypto.aesCbcDecrypt: iv must be a string");
    return strOut(aesCbcDecrypt(key, iv, ct));
}
PValue *biAesCtrEncrypt(PEnv *, int64_t n, PValue **a) {
    string key, data, iv;
    if (!getKey(a, n, 0, key)) p_raise(P_ERR_TYPE, "crypto.aesCtrEncrypt: key must be a string");
    if (!getRaw(a, n, 1, data)) p_raise(P_ERR_TYPE, "crypto.aesCtrEncrypt: expects (key, data[, iv])");
    if (n <= 2) iv = randomBytes(16);
    else if (!getKey(a, n, 2, iv)) p_raise(P_ERR_TYPE, "crypto.aesCtrEncrypt: iv must be a string");
    return strOut(toHex(aesCtr(key, iv, data, false)));
}
PValue *biAesCtrDecrypt(PEnv *, int64_t n, PValue **a) {
    string key, ct, iv;
    if (!getKey(a, n, 0, key)) p_raise(P_ERR_TYPE, "crypto.aesCtrDecrypt: key must be a string");
    if (!getKey(a, n, 1, ct)) p_raise(P_ERR_TYPE, "crypto.aesCtrDecrypt: expects (key, ciphertext[, iv])");
    if (!getKey(a, n, 2, iv)) p_raise(P_ERR_TYPE, "crypto.aesCtrDecrypt: iv must be a string");
    return strOut(aesCtr(key, iv, ct, false));
}

PValue *biRandomBytes(PEnv *, int64_t n, PValue **a) {
    long long cnt = 16; getInt(a, n, 0, cnt);
    if (cnt < 0 || cnt > (1<<24)) p_raise(P_ERR_TYPE, "crypto.randomBytes: count out of range");
    return strOut(randomBytes((size_t)cnt));
}
PValue *biRandomInt(PEnv *, int64_t n, PValue **a) {
    long long lo = 0, hi = 0;
    if (!getInt(a, n, 0, lo) || !getInt(a, n, 1, hi))
        p_raise(P_ERR_TYPE, "crypto.randomInt: expects (min, max)");
    if (lo > hi) p_raise(P_ERR_TYPE, "crypto.randomInt: min must be <= max");
    if (lo == hi) return p_int(lo);
    // Unsigned distance also handles a range spanning both signed extremes.
    uint64_t distance = (uint64_t)hi - (uint64_t)lo;
    if (distance == UINT64_MAX) {
        string r = randomBytes(8); uint64_t val = 0;
        for (unsigned char c : r) val = (val << 8) | c;
        return p_int((long long)val);
    }
    uint64_t range = distance + 1;
    uint64_t threshold = -range % range;
    uint64_t val;
    do {
        string r = randomBytes(8); val = 0;
        for (unsigned char c : r) val = (val << 8) | c;
    } while (val < threshold);
    return p_int((long long)((uint64_t)lo + val % range));
}
PValue *biUuid4(PEnv *, int64_t, PValue **) {
    string b = randomBytes(16);
    b[6] = (char)((b[6] & 0x0f) | 0x40);
    b[8] = (char)((b[8] & 0x3f) | 0x80);
    static const char *h = "0123456789abcdef";
    string u(36,0);
    auto put=[&](int pos, uint8_t byte){ u[pos]=h[byte>>4]; u[pos+1]=h[byte&0xf]; };
    put(0,(uint8_t)b[0]);put(2,(uint8_t)b[1]);put(4,(uint8_t)b[2]);put(6,(uint8_t)b[3]);
    u[8]='-';
    put(9,(uint8_t)b[4]);put(11,(uint8_t)b[5]);
    u[13]='-';
    put(14,(uint8_t)b[6]);put(16,(uint8_t)b[7]);
    u[18]='-';
    put(19,(uint8_t)b[8]);put(21,(uint8_t)b[9]);
    u[23]='-';
    put(24,(uint8_t)b[10]);put(26,(uint8_t)b[11]);put(28,(uint8_t)b[12]);put(30,(uint8_t)b[13]);
    put(32,(uint8_t)b[14]);put(34,(uint8_t)b[15]);
    return strOut(u);
}
PValue *biConstantTimeCompare(PEnv *, int64_t n, PValue **a) {
    string x, y;
    if (!getRaw(a, n, 0, x) || !getRaw(a, n, 1, y)) p_raise(P_ERR_TYPE, "crypto.constantTimeCompare: expects two strings");
    // Lengths are public; use the full size and do not short-circuit bytes.
    volatile uint8_t diff = (x.size() == y.size()) ? 0 : 1;
    size_t m = std::min(x.size(), y.size());
    for (size_t i=0;i<m;i++) diff |= (uint8_t)(x[i] ^ y[i]);
    return p_bool(diff == 0);
}

PValue *crypto_init(PEnv *env, int64_t, PValue **) {
    auto def = [&](const char *name, PFunction f, int64_t ar) {
        p_env_define(env, name, p_function(f, env, "", ar, 0, 0));
    };
    def("hexEncode", biHexEncode, 1);
    def("hexDecode", biHexDecode, 1);
    def("base64Encode", biB64Encode, 1);
    def("base64Decode", biB64Decode, 1);
    def("base64UrlEncode", biB64UrlEncode, 1);
    def("base64UrlDecode", biB64UrlDecode, 1);
    def("hash", biHash, 2);
    def("md5", biMd5, 1);
    def("sha1", biSha1, 1);
    def("sha224", biSha224, 1);
    def("sha256", biSha256, 1);
    def("sha384", biSha384, 1);
    def("sha512", biSha512, 1);
    def("sha3_256", biSha3_256, 1);
    def("sha3_512", biSha3_512, 1);
    def("blake2b", biBlake2b, 1);
    def("blake2s", biBlake2s, 1);
    def("hmac", biHmac, 3);
    def("pbkdf2", biPbkdf2, 3);
    def("newHash", biNewHash, 1);
    def("aesGcmEncrypt", biAesGcmEncrypt, 2);
    def("aesGcmDecrypt", biAesGcmDecrypt, 2);
    def("aesCbcEncrypt", biAesCbcEncrypt, 2);
    def("aesCbcDecrypt", biAesCbcDecrypt, 3);
    def("aesCtrEncrypt", biAesCtrEncrypt, 2);
    def("aesCtrDecrypt", biAesCtrDecrypt, 2);
    def("randomBytes", biRandomBytes, 0);
    def("randomInt", biRandomInt, 2);
    def("uuid4", biUuid4, 0);
    def("constantTimeCompare", biConstantTimeCompare, 2);
    return p_nil();
}

} // namespace

extern "C" void piskra_register_crypto_builtin(void) {
    p_module_register("crypto", "crypto", crypto_init,
        "hexEncode,hexDecode,base64Encode,base64Decode,base64UrlEncode,base64UrlDecode,"
        "hash,md5,sha1,sha224,sha256,sha384,sha512,sha3_256,sha3_512,blake2b,blake2s,"
        "hmac,pbkdf2,newHash,aesGcmEncrypt,aesGcmDecrypt,aesCbcEncrypt,aesCbcDecrypt,"
        "aesCtrEncrypt,aesCtrDecrypt,randomBytes,randomInt,uuid4,constantTimeCompare", 1);
}
