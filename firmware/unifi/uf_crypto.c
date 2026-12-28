/*
 * AES-128 (FIPS-197), CBC with PKCS#7, and GCM (SP 800-38D) with the 16-byte
 * nonce the UniFi inform protocol uses. Byte-oriented for the 8051: no T-tables,
 * the S-boxes are generated into XDATA on first use.
 */
#include "uf_crypto.h"

#ifdef __SDCC
#pragma codeseg BANK5
#pragma constseg BANK5
#endif

static const uint8_t sbox[256] = {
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
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};
static const uint8_t rsbox[256] = {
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
	0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};
static UF_X uint8_t rk[176];

/* Scratch shared by the block functions and GHASH */
static UF_X uint8_t t[4];
static UF_X uint8_t s16[16];
static UF_X uint8_t gh_h[16];
static UF_X uint8_t gh_y[16];
static UF_X uint8_t gh_z[16];
static UF_X uint8_t gh_v[16];
static UF_X uint8_t ctr[16];
static UF_X uint8_t ek_j0[16];
static UF_X uint8_t ks[16];

/*
 * State that stays live across a call is kept at file scope: SDCC must reload
 * globals after a call, while locals it caches would be spilled to internal RAM.
 */
static UF_X uint16_t c_off;
static UF_X const uint8_t * UF_X c_prev;
static UF_X uint8_t c_n;
static UF_X uint8_t * UF_X c_buf;
static UF_X uint8_t * UF_X c_dst;
static UF_X const uint8_t * UF_X c_src;
static UF_X uint16_t c_len;

#define XTIME(x)	((uint8_t)(((x) << 1) ^ (((x) & 0x80) ? 0x1b : 0x00)))

#define ROTL8(x, s)	((uint8_t)(((x) << (s)) | ((x) >> (8 - (s)))))

void uf_aes_setkey(UF_X const uint8_t * UF_X key) UF_BANKED
{
	UF_X uint8_t i, rcon = 1, tmp;

	for (i = 0; i < 16; i++)
		rk[i] = key[i];
	for (i = 16; i < 176; i += 4) {
		t[0] = rk[i - 4]; t[1] = rk[i - 3]; t[2] = rk[i - 2]; t[3] = rk[i - 1];
		if ((i & 15) == 0) {
			tmp = t[0];
			t[0] = sbox[t[1]] ^ rcon;
			t[1] = sbox[t[2]];
			t[2] = sbox[t[3]];
			t[3] = sbox[tmp];
			rcon = XTIME(rcon);
		}
		rk[i] = rk[i - 16] ^ t[0];
		rk[i + 1] = rk[i - 15] ^ t[1];
		rk[i + 2] = rk[i - 14] ^ t[2];
		rk[i + 3] = rk[i - 13] ^ t[3];
	}
}

static void add_round_key(UF_X uint8_t * UF_X b, UF_X uint8_t round)
{
	UF_X uint8_t i;
	UF_X uint8_t * UF_X k = rk + (uint8_t)(round << 4);

	for (i = 0; i < 16; i++)
		b[i] ^= k[i];
}

/* State is column-major: b[4*c + r] */
static void shift_rows(UF_X uint8_t * UF_X b, UF_X uint8_t inv)
{
	UF_X uint8_t r, c, n;

	for (r = 1; r < 4; r++) {
		for (c = 0; c < 4; c++)
			t[c] = b[(c << 2) + r];
		for (c = 0; c < 4; c++) {
			n = inv ? (uint8_t)((c + 4 - r) & 3) : (uint8_t)((c + r) & 3);
			b[(c << 2) + r] = t[n];
		}
	}
}

static UF_X uint8_t m_a0, m_a1, m_a2, m_a3, m_all, m_x;

static void mix_column(UF_X uint8_t * UF_X col)
{
	m_a0 = col[0]; m_a1 = col[1]; m_a2 = col[2]; m_a3 = col[3];
	m_all = m_a0 ^ m_a1 ^ m_a2 ^ m_a3;
	m_x = m_a0 ^ m_a1; col[0] ^= m_all ^ XTIME(m_x);
	m_x = m_a1 ^ m_a2; col[1] ^= m_all ^ XTIME(m_x);
	m_x = m_a2 ^ m_a3; col[2] ^= m_all ^ XTIME(m_x);
	m_x = m_a3 ^ m_a0; col[3] ^= m_all ^ XTIME(m_x);
}

/* InvMixColumns = MixColumns after pre-multiplying with {04}x^2 + {05} */
static void inv_mix_column(UF_X uint8_t * UF_X col)
{
	m_x = col[0] ^ col[2]; m_x = XTIME(m_x); m_a0 = XTIME(m_x);
	m_x = col[1] ^ col[3]; m_x = XTIME(m_x); m_a1 = XTIME(m_x);
	col[0] ^= m_a0; col[1] ^= m_a1; col[2] ^= m_a0; col[3] ^= m_a1;
	mix_column(col);
}

void uf_aes_encrypt(UF_X uint8_t * UF_X blk) UF_BANKED
{
	UF_X uint8_t round, i;

	add_round_key(blk, 0);
	for (round = 1; round <= 10; round++) {
		for (i = 0; i < 16; i++)
			blk[i] = sbox[blk[i]];
		shift_rows(blk, 0);
		if (round != 10)
			for (i = 0; i < 16; i += 4)
				mix_column(blk + i);
		add_round_key(blk, round);
	}
}

void uf_aes_decrypt(UF_X uint8_t * UF_X blk) UF_BANKED
{
	UF_X uint8_t round, i;

	add_round_key(blk, 10);
	for (round = 9; ; round--) {
		shift_rows(blk, 1);
		for (i = 0; i < 16; i++)
			blk[i] = rsbox[blk[i]];
		add_round_key(blk, round);
		if (!round)
			break;
		for (i = 0; i < 16; i += 4)
			inv_mix_column(blk + i);
	}
}

uint16_t uf_pkcs7_pad(UF_X uint8_t * UF_X buf, UF_X uint16_t len) UF_BANKED
{
	UF_X uint8_t pad = (uint8_t)(16 - (len & 15));
	UF_X uint8_t i;

	for (i = 0; i < pad; i++)
		buf[len + i] = pad;
	return len + pad;
}

void uf_cbc_encrypt(UF_X const uint8_t * UF_X iv, UF_X uint8_t * UF_X buf, UF_X uint16_t len) UF_BANKED
{
	UF_X uint8_t i;

	c_prev = iv;
	for (c_off = 0; c_off < len; c_off += 16) {
		for (i = 0; i < 16; i++)
			buf[c_off + i] ^= c_prev[i];
		c_prev = buf + c_off;
		uf_aes_encrypt(buf + c_off);
	}
}

uint16_t uf_cbc_decrypt(UF_X const uint8_t * UF_X iv, UF_X uint8_t * UF_X buf, UF_X uint16_t len) UF_BANKED
{
	UF_X uint8_t i, pad, bad;

	if (!len || (len & 15))
		return UF_CBC_BAD;
	c_buf = buf;
	c_len = len;
	for (i = 0; i < 16; i++)
		gh_v[i] = iv[i];		// previous ciphertext block
	for (c_off = 0; c_off < c_len; c_off += 16) {
		c_dst = c_buf + c_off;
		uf_memcpy(s16, c_dst, 16);
		uf_aes_decrypt(c_dst);
		uf_memcpy(ks, c_dst, 16);
		for (i = 0; i < 16; i++) {
			ks[i] ^= gh_v[i];
			gh_v[i] = s16[i];
		}
		uf_memcpy(c_dst, ks, 16);
	}
	buf = c_buf;
	len = c_len;
	pad = buf[len - 1];
	if (pad == 0 || pad > 16)
		return UF_CBC_BAD;
	bad = 0;
	for (i = 1; i <= pad; i++)
		bad |= buf[len - i] ^ pad;
	if (bad)
		return UF_CBC_BAD;
	return len - pad;
}

/* gh_y = gh_y * gh_h in GF(2^128), bit-reflected as in SP 800-38D */
static void gf_mul(void)
{
	UF_X uint8_t i, j, m, lsb;

	for (i = 0; i < 16; i++) {
		gh_z[i] = 0;
		gh_v[i] = gh_h[i];
	}
	for (i = 0; i < 16; i++) {
		for (m = 0x80; m; m >>= 1) {
			if (gh_y[i] & m)
				for (j = 0; j < 16; j++)
					gh_z[j] ^= gh_v[j];
			lsb = gh_v[15] & 1;
			for (j = 15; j; j--)
				gh_v[j] = (uint8_t)((gh_v[j] >> 1) | (gh_v[j - 1] << 7));
			gh_v[0] >>= 1;
			if (lsb)
				gh_v[0] ^= 0xe1;
		}
	}
	for (i = 0; i < 16; i++)
		gh_y[i] = gh_z[i];
}

/* Absorbs data, zero-padding the final partial block */
static void ghash_update(UF_X const uint8_t * UF_X p, UF_X uint16_t len)
{
	UF_X uint8_t i;

	c_src = p;
	c_len = len;
	for (c_off = 0; c_off < c_len; c_off += c_n) {
		c_n = (c_len - c_off) > 16 ? 16 : (uint8_t)(c_len - c_off);
		for (i = 0; i < c_n; i++)
			gh_y[i] ^= c_src[c_off + i];
		gf_mul();
	}
}

static void ghash_lengths(UF_X uint32_t a_bits, UF_X uint32_t c_bits)
{
	UF_X uint8_t i;

	for (i = 0; i < 16; i++)
		s16[i] = 0;
	s16[4] = (uint8_t)(a_bits >> 24); s16[5] = (uint8_t)(a_bits >> 16);
	s16[6] = (uint8_t)(a_bits >> 8); s16[7] = (uint8_t)a_bits;
	s16[12] = (uint8_t)(c_bits >> 24); s16[13] = (uint8_t)(c_bits >> 16);
	s16[14] = (uint8_t)(c_bits >> 8); s16[15] = (uint8_t)c_bits;
	ghash_update(s16, 16);
}

static void ghash_reset(void)
{
	UF_X uint8_t i;

	for (i = 0; i < 16; i++)
		gh_y[i] = 0;
}

/* Derives H, J0 = GHASH(IV || len) for a non-96-bit IV, and E(K, J0) */
static void gcm_start(UF_X const uint8_t * UF_X iv)
{
	UF_X uint8_t i;

	for (i = 0; i < 16; i++)
		gh_h[i] = 0;
	uf_aes_encrypt(gh_h);
	ghash_reset();
	ghash_update(iv, 16);
	ghash_lengths(0, 128);
	for (i = 0; i < 16; i++)
		ctr[i] = ek_j0[i] = gh_y[i];
	uf_aes_encrypt(ek_j0);
}

static void gctr(UF_X uint8_t * UF_X buf, UF_X uint16_t len)
{
	UF_X uint8_t i;

	for (c_off = 0; c_off < len; c_off += 16) {
		for (i = 15; i >= 12; i--)
			if (++ctr[i])
				break;
		for (i = 0; i < 16; i++)
			ks[i] = ctr[i];
		uf_aes_encrypt(ks);
		c_n = (len - c_off) > 16 ? 16 : (uint8_t)(len - c_off);
		for (i = 0; i < c_n; i++)
			buf[c_off + i] ^= ks[i];
	}
}

/* Tag into s16 for ciphertext buf */
static void gcm_tag(UF_X const uint8_t * UF_X aad, UF_X uint8_t aad_len,
		    UF_X const uint8_t * UF_X buf, UF_X uint16_t len)
{
	UF_X uint8_t i;

	ghash_reset();
	ghash_update(aad, aad_len);
	ghash_update(buf, len);
	ghash_lengths((uint32_t)aad_len << 3, (uint32_t)len << 3);
	for (i = 0; i < 16; i++)
		s16[i] = gh_y[i] ^ ek_j0[i];
}

UF_X struct uf_gcm_args uf_gcm;

void uf_gcm_seal(void) UF_BANKED
{
	gcm_start(uf_gcm.iv);
	gctr(uf_gcm.buf, uf_gcm.len);
	gcm_tag(uf_gcm.aad, uf_gcm.aad_len, uf_gcm.buf, uf_gcm.len);
	uf_memcpy(uf_gcm.tag, s16, 16);
}

uint8_t uf_gcm_open(void) UF_BANKED
{
	gcm_start(uf_gcm.iv);
	gcm_tag(uf_gcm.aad, uf_gcm.aad_len, uf_gcm.buf, uf_gcm.len);
	if (!uf_memeq_ct(s16, uf_gcm.tag, 16))
		return 0;
	gctr(uf_gcm.buf, uf_gcm.len);
	return 1;
}
