#include "qrcode.h"

#include <string.h>

// ISO/IEC 18004 Version 1..4, Error Correction Level M parameters
// Version 1 (21x21): 1 block, 16 data cw, 10 ec cw (max 14 bytes in Byte mode)
// Version 2 (25x25): 1 block, 28 data cw, 16 ec cw (max 26 bytes in Byte mode)
// Version 3 (29x29): 1 block, 44 data cw, 26 ec cw (max 42 bytes in Byte mode)
// Version 4 (33x33): 2 blocks, 32 data cw each (64 total), 18 ec cw each (max 62 bytes in Byte mode)
typedef struct {
	int version;
	int size;
	int total_data_cw;
	int num_blocks;
	int block_data_cw;
	int block_ec_cw;
	int align_pos; // 0 for v1, else center coordinate of single alignment pattern
} QrVerSpec;

static const QrVerSpec QR_SPECS[4] = {
	{ 1, 21, 16, 1, 16, 10, 0 },
	{ 2, 25, 28, 1, 28, 16, 18 },
	{ 3, 29, 44, 1, 44, 26, 22 },
	{ 4, 33, 64, 2, 32, 18, 26 },
};

// GF(256) multiply with primitive polynomial 0x11D (x^8 + x^4 + x^3 + x^2 + 1)
static uint8_t gf_mul(uint8_t a, uint8_t b)
{
	uint8_t r = 0;
	for (int i = 0; i < 8; i++) {
		if (b & 1)
			r ^= a;
		uint8_t hi = a & 0x80;
		a = (uint8_t)(a << 1);
		if (hi)
			a ^= 0x1D;
		b >>= 1;
	}
	return r;
}

static void rs_compute_ec(const uint8_t *data, int data_len, uint8_t *ec_out, int ec_len)
{
	// Build generator polynomial (x - a^0)(x - a^1)...(x - a^(ec_len-1))
	uint8_t gen[32];
	memset(gen, 0, sizeof(gen));
	gen[ec_len - 1] = 1;
	uint8_t root = 1;
	for (int i = 0; i < ec_len; i++) {
		for (int j = 0; j < ec_len; j++) {
			gen[j] = gf_mul(gen[j], root);
			if (j + 1 < ec_len)
				gen[j] ^= gen[j + 1];
		}
		root = gf_mul(root, 0x02);
	}

	memset(ec_out, 0, (size_t)ec_len);
	for (int i = 0; i < data_len; i++) {
		uint8_t factor = data[i] ^ ec_out[0];
		memmove(ec_out, ec_out + 1, (size_t)(ec_len - 1));
		ec_out[ec_len - 1] = 0;
		for (int j = 0; j < ec_len; j++)
			ec_out[j] ^= gf_mul(gen[j], factor);
	}
}

static void set_func(uint8_t *mod, uint8_t *is_func, int size, int x, int y, bool dark)
{
	if (x < 0 || y < 0 || x >= size || y >= size)
		return;
	mod[y * size + x] = dark ? 1 : 0;
	is_func[y * size + x] = 1;
}

static void draw_finder(uint8_t *mod, uint8_t *is_func, int size, int cx, int cy)
{
	for (int dy = -4; dy <= 4; dy++) {
		for (int dx = -4; dx <= 4; dx++) {
			int dist = (dx < 0 ? -dx : dx);
			int ady = (dy < 0 ? -dy : dy);
			if (ady > dist)
				dist = ady;
			bool dark = (dist != 2 && dist != 4);
			set_func(mod, is_func, size, cx + dx, cy + dy, dark);
		}
	}
}

static void draw_alignment(uint8_t *mod, uint8_t *is_func, int size, int cx, int cy)
{
	for (int dy = -2; dy <= 2; dy++) {
		for (int dx = -2; dx <= 2; dx++) {
			int dist = (dx < 0 ? -dx : dx);
			int ady = (dy < 0 ? -dy : dy);
			if (ady > dist)
				dist = ady;
			set_func(mod, is_func, size, cx + dx, cy + dy, dist != 1);
		}
	}
}

static void draw_format_bits(uint8_t *mod, uint8_t *is_func, int size, int mask)
{
	// ECC Level M format indicator bits = 00 (binary)
	int data = (0 << 3) | (mask & 7);
	int rem = data;
	for (int i = 0; i < 10; i++)
		rem = (rem << 1) ^ ((rem >> 9) * 0x537);
	int bits = ((data << 10) | rem) ^ 0x5412;

	// First copy around top-left finder
	for (int i = 0; i <= 5; i++)
		set_func(mod, is_func, size, 8, i, ((bits >> i) & 1) != 0);
	set_func(mod, is_func, size, 8, 7, ((bits >> 6) & 1) != 0);
	set_func(mod, is_func, size, 8, 8, ((bits >> 7) & 1) != 0);
	set_func(mod, is_func, size, 7, 8, ((bits >> 8) & 1) != 0);
	for (int i = 9; i < 15; i++)
		set_func(mod, is_func, size, 14 - i, 8, ((bits >> i) & 1) != 0);

	// Second copy around top-right and bottom-left finders
	for (int i = 0; i < 8; i++)
		set_func(mod, is_func, size, size - 1 - i, 8, ((bits >> i) & 1) != 0);
	for (int i = 8; i < 15; i++)
		set_func(mod, is_func, size, 8, size - 15 + i, ((bits >> i) & 1) != 0);
	// Fixed dark module
	set_func(mod, is_func, size, 8, size - 8, true);
}

static bool mask_bit(int mask, int x, int y)
{
	switch (mask) {
	case 0: return ((x + y) % 2) == 0;
	case 1: return (y % 2) == 0;
	case 2: return (x % 3) == 0;
	case 3: return ((x + y) % 3) == 0;
	case 4: return (((x / 3) + (y / 2)) % 2) == 0;
	case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
	case 6: return (((x * y) % 2 + (x * y) % 3) % 2) == 0;
	case 7: return (((x + y) % 2 + (x * y) % 3) % 2) == 0;
	default: return false;
	}
}

static int penalty_score(const uint8_t *mod, int size)
{
	int pen = 0;
	// Rule 1: runs of >= 5 same-colored modules in rows and columns
	for (int y = 0; y < size; y++) {
		int run_c = mod[y * size];
		int run_l = 1;
		for (int x = 1; x < size; x++) {
			int c = mod[y * size + x];
			if (c == run_c) {
				run_l++;
			} else {
				if (run_l >= 5) pen += 3 + (run_l - 5);
				run_c = c;
				run_l = 1;
			}
		}
		if (run_l >= 5) pen += 3 + (run_l - 5);
	}
	for (int x = 0; x < size; x++) {
		int run_c = mod[x];
		int run_l = 1;
		for (int y = 1; y < size; y++) {
			int c = mod[y * size + x];
			if (c == run_c) {
				run_l++;
			} else {
				if (run_l >= 5) pen += 3 + (run_l - 5);
				run_c = c;
				run_l = 1;
			}
		}
		if (run_l >= 5) pen += 3 + (run_l - 5);
	}
	// Rule 2: 2x2 same-colored blocks
	for (int y = 0; y < size - 1; y++) {
		for (int x = 0; x < size - 1; x++) {
			int c = mod[y * size + x];
			if (c == mod[y * size + x + 1] &&
			    c == mod[(y + 1) * size + x] &&
			    c == mod[(y + 1) * size + x + 1]) {
				pen += 3;
			}
		}
	}
	// Rule 4: dark/light balance
	int dark = 0;
	for (int i = 0; i < size * size; i++)
		dark += mod[i];
	int total = size * size;
	int k = (dark * 20 - total * 10);
	if (k < 0) k = -k;
	pen += (k / total) * 10;
	return pen;
}

static void qr_put_bits(uint8_t *buf, int *bit_pos, uint32_t val, int nbits)
{
	for (int i = nbits - 1; i >= 0; i--) {
		if ((val >> i) & 1u)
			buf[*bit_pos >> 3] |= (uint8_t)(1u << (7 - (*bit_pos & 7)));
		(*bit_pos)++;
	}
}

bool qrcode_encode_text(const char *text, QrCode *out)
{
	if (!text || !out)
		return false;
	size_t len = strlen(text);
	if (len == 0 || len > 62)
		return false;

	// Choose smallest Version 1..4 whose Byte-mode capacity (total_data_cw - 2) fits len
	const QrVerSpec *spec = NULL;
	for (int i = 0; i < 4; i++) {
		if ((int)len <= QR_SPECS[i].total_data_cw - 2) {
			spec = &QR_SPECS[i];
			break;
		}
	}
	if (!spec)
		return false;

	// 1) Build Byte-mode bitstream: mode(0100) + len(8 bits) + payload + terminator(0000) + pad
	uint8_t data_cw[80];
	memset(data_cw, 0, sizeof(data_cw));
	int bit_pos = 0;

	qr_put_bits(data_cw, &bit_pos, 0x4u, 4); // Byte mode
	qr_put_bits(data_cw, &bit_pos, (uint32_t)len, 8);
	for (size_t i = 0; i < len; i++)
		qr_put_bits(data_cw, &bit_pos, (uint8_t)text[i], 8);

	int cap_bits = spec->total_data_cw * 8;
	int term = cap_bits - bit_pos;
	if (term > 4) term = 4;
	if (term > 0) qr_put_bits(data_cw, &bit_pos, 0, term);
	while (bit_pos & 7)
		qr_put_bits(data_cw, &bit_pos, 0, 1);

	static const uint8_t PAD_BYTES[2] = { 0xEC, 0x11 };
	int pad_idx = 0;
	while ((bit_pos >> 3) < spec->total_data_cw) {
		qr_put_bits(data_cw, &bit_pos, PAD_BYTES[pad_idx & 1], 8);
		pad_idx++;
	}

	// 2) Reed-Solomon ECC per block + interleave into final codeword stream
	uint8_t ec_blocks[2][32];
	for (int b = 0; b < spec->num_blocks; b++) {
		rs_compute_ec(data_cw + b * spec->block_data_cw, spec->block_data_cw, ec_blocks[b], spec->block_ec_cw);
	}

	uint8_t final_cw[128];
	int fcw_len = 0;
	for (int i = 0; i < spec->block_data_cw; i++) {
		for (int b = 0; b < spec->num_blocks; b++)
			final_cw[fcw_len++] = data_cw[b * spec->block_data_cw + i];
	}
	for (int i = 0; i < spec->block_ec_cw; i++) {
		for (int b = 0; b < spec->num_blocks; b++)
			final_cw[fcw_len++] = ec_blocks[b][i];
	}

	// 3) Draw function patterns
	int size = spec->size;
	uint8_t base_mod[QR_MAX_SIZE * QR_MAX_SIZE];
	uint8_t is_func[QR_MAX_SIZE * QR_MAX_SIZE];
	memset(base_mod, 0, sizeof(base_mod));
	memset(is_func, 0, sizeof(is_func));

	// Timing patterns
	for (int i = 0; i < size; i++) {
		set_func(base_mod, is_func, size, 6, i, (i % 2) == 0);
		set_func(base_mod, is_func, size, i, 6, (i % 2) == 0);
	}
	// Three finder patterns
	draw_finder(base_mod, is_func, size, 3, 3);
	draw_finder(base_mod, is_func, size, size - 4, 3);
	draw_finder(base_mod, is_func, size, 3, size - 4);
	// Alignment pattern (Versions 2..4 have one at (align_pos, align_pos))
	if (spec->align_pos > 0)
		draw_alignment(base_mod, is_func, size, spec->align_pos, spec->align_pos);
	// Reserve format areas with dummy mask 0
	draw_format_bits(base_mod, is_func, size, 0);

	// 4) Place data + ECC bits in standard upward/downward zig-zag columns
	int bit_idx = 0;
	int total_bits = fcw_len * 8;
	for (int right = size - 1; right >= 1; right -= 2) {
		if (right == 6)
			right = 5; // Skip vertical timing column
		for (int vert = 0; vert < size; vert++) {
			for (int j = 0; j < 2; j++) {
				int x = right - j;
				bool upward = (((right + 1) & 2) == 0);
				int y = upward ? (size - 1 - vert) : vert;
				if (!is_func[y * size + x]) {
					bool dark = false;
					if (bit_idx < total_bits)
						dark = ((final_cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1u) != 0;
					base_mod[y * size + x] = dark ? 1 : 0;
					bit_idx++;
				}
			}
		}
	}

	// 5) Try all 8 masks and pick the lowest penalty
	int best_mask = 0;
	int best_pen = 0x7FFFFFFF;
	uint8_t cand[QR_MAX_SIZE * QR_MAX_SIZE];

	for (int m = 0; m < 8; m++) {
		memcpy(cand, base_mod, (size_t)(size * size));
		for (int y = 0; y < size; y++) {
			for (int x = 0; x < size; x++) {
				if (!is_func[y * size + x] && mask_bit(m, x, y))
					cand[y * size + x] ^= 1;
			}
		}
		draw_format_bits(cand, is_func, size, m);
		int p = penalty_score(cand, size);
		if (p < best_pen) {
			best_pen = p;
			best_mask = m;
		}
	}

	// Apply best mask to output
	out->size = size;
	memcpy(out->modules, base_mod, (size_t)(size * size));
	for (int y = 0; y < size; y++) {
		for (int x = 0; x < size; x++) {
			if (!is_func[y * size + x] && mask_bit(best_mask, x, y))
				out->modules[y * size + x] ^= 1;
		}
	}
	draw_format_bits(out->modules, is_func, size, best_mask);
	return true;
}
