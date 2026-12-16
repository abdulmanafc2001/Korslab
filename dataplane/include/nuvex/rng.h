/* Small deterministic PRNG (xoshiro256** seeded by splitmix64). Test infrastructure only. */
#ifndef NVX_RNG_H
#define NVX_RNG_H

#include <stdint.h>

struct nvx_rng {
	uint64_t s[4];
};

static inline uint64_t
nvx_splitmix64(uint64_t *x)
{
	uint64_t z = (*x += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static inline void
nvx_rng_seed(struct nvx_rng *r, uint64_t seed)
{
	for (int i = 0; i < 4; i++) {
		r->s[i] = nvx_splitmix64(&seed);
	}
}

static inline uint64_t
nvx_rotl(uint64_t x, int k)
{
	return (x << k) | (x >> (64 - k));
}

static inline uint64_t
nvx_rng_next(struct nvx_rng *r)
{
	uint64_t *s = r->s;
	uint64_t res = nvx_rotl(s[1] * 5, 7) * 9;
	uint64_t t = s[1] << 17;

	s[2] ^= s[0];
	s[3] ^= s[1];
	s[1] ^= s[2];
	s[0] ^= s[3];
	s[2] ^= t;
	s[3] = nvx_rotl(s[3], 45);
	return res;
}

/* uniform in [0, n) */
static inline uint64_t
nvx_rng_below(struct nvx_rng *r, uint64_t n)
{
	return n ? nvx_rng_next(r) % n : 0;
}

/* true with probability pct/100 */
static inline int
nvx_rng_pct(struct nvx_rng *r, unsigned pct)
{
	return nvx_rng_below(r, 100) < pct;
}

#endif
