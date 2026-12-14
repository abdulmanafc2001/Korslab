/* Small deterministic PRNG (xoshiro256** seeded by splitmix64). Test infrastructure only. */
#ifndef SDS_RNG_H
#define SDS_RNG_H

#include <stdint.h>

struct sds_rng {
	uint64_t s[4];
};

static inline uint64_t
sds_splitmix64(uint64_t *x)
{
	uint64_t z = (*x += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static inline void
sds_rng_seed(struct sds_rng *r, uint64_t seed)
{
	for (int i = 0; i < 4; i++) {
		r->s[i] = sds_splitmix64(&seed);
	}
}

static inline uint64_t
sds_rotl(uint64_t x, int k)
{
	return (x << k) | (x >> (64 - k));
}

static inline uint64_t
sds_rng_next(struct sds_rng *r)
{
	uint64_t *s = r->s;
	uint64_t res = sds_rotl(s[1] * 5, 7) * 9;
	uint64_t t = s[1] << 17;

	s[2] ^= s[0];
	s[3] ^= s[1];
	s[1] ^= s[2];
	s[0] ^= s[3];
	s[2] ^= t;
	s[3] = sds_rotl(s[3], 45);
	return res;
}

/* uniform in [0, n) */
static inline uint64_t
sds_rng_below(struct sds_rng *r, uint64_t n)
{
	return n ? sds_rng_next(r) % n : 0;
}

/* true with probability pct/100 */
static inline int
sds_rng_pct(struct sds_rng *r, unsigned pct)
{
	return sds_rng_below(r, 100) < pct;
}

#endif
