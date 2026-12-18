/*
 * Standalone SHA-256 implementation used by the fixed PascalPost source.
 * This is deliberately kept in the independent upstream-port tree so the
 * original firmware admission path remains self-contained and deterministic.
 */
#ifndef PASCALPOST_SHA256_01_H
#define PASCALPOST_SHA256_01_H

struct Sha256 { uint32_t h[8]; uint64_t n; uint8_t b[64]; uint32_t used; };
static inline uint32_t pp_rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }
static inline uint32_t pp_ch(uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (~x & z); }
static inline uint32_t pp_maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (x & z) ^ (y & z); }
static inline uint32_t pp_bsig0(uint32_t x) { return pp_rotr(x,2) ^ pp_rotr(x,13) ^ pp_rotr(x,22); }
static inline uint32_t pp_bsig1(uint32_t x) { return pp_rotr(x,6) ^ pp_rotr(x,11) ^ pp_rotr(x,25); }
static inline uint32_t pp_ssig0(uint32_t x) { return pp_rotr(x,7) ^ pp_rotr(x,18) ^ (x >> 3); }
static inline uint32_t pp_ssig1(uint32_t x) { return pp_rotr(x,17) ^ pp_rotr(x,19) ^ (x >> 10); }
static const uint32_t pp_k[64] = {
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
  0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
  0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
  0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
  0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
static inline void sha256Block(Sha256 *s, const uint8_t *p) {
  uint32_t w[64]; for (uint32_t i=0;i<16;i++) w[i]=(uint32_t)p[i*4]<<24|(uint32_t)p[i*4+1]<<16|(uint32_t)p[i*4+2]<<8|p[i*4+3];
  for (uint32_t i=16;i<64;i++) w[i]=pp_ssig1(w[i-2])+w[i-7]+pp_ssig0(w[i-15])+w[i-16];
  uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
  for (uint32_t i=0;i<64;i++) { uint32_t t1=h+pp_bsig1(e)+pp_ch(e,f,g)+pp_k[i]+w[i], t2=pp_bsig0(a)+pp_maj(a,b,c); h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
  s->h[0]+=a;s->h[1]+=b;s->h[2]+=c;s->h[3]+=d;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=h;
}
static inline void sha256Init(Sha256 *s) { const uint32_t v[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}; for (uint32_t i=0;i<8;i++) s->h[i]=v[i]; s->n=0; s->used=0; }
static inline void sha256Update(Sha256 *s, const uint8_t *p, uint32_t n) { s->n += n; while (n) { uint32_t k=64-s->used; if(k>n)k=n; for(uint32_t i=0;i<k;i++)s->b[s->used+i]=p[i]; s->used+=k;p+=k;n-=k; if(s->used==64){sha256Block(s,s->b);s->used=0;} } }
static inline void sha256Final(Sha256 *s, uint8_t out[32]) { uint64_t bits=s->n*8; s->b[s->used++]=0x80; if(s->used>56){while(s->used<64)s->b[s->used++]=0;sha256Block(s,s->b);s->used=0;} while(s->used<56)s->b[s->used++]=0; for(int i=7;i>=0;i--)s->b[s->used++]=(uint8_t)(bits>>(i*8)); sha256Block(s,s->b); for(uint32_t i=0;i<8;i++){out[i*4]=(uint8_t)(s->h[i]>>24);out[i*4+1]=(uint8_t)(s->h[i]>>16);out[i*4+2]=(uint8_t)(s->h[i]>>8);out[i*4+3]=(uint8_t)s->h[i];} }
#endif
