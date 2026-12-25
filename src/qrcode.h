#ifndef WAVE360_QRCODE_H
#define WAVE360_QRCODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Supports QR Code Versions 1..4 (21x21 up to 33x33 modules, ECC Level M, up to 64 UTF-8 bytes)
enum {
	QR_MAX_SIZE = 33,
};

typedef struct {
	int size; // Module width/height (21, 25, 29, or 33)
	uint8_t modules[QR_MAX_SIZE * QR_MAX_SIZE]; // 1 = dark, 0 = light
} QrCode;

// Encode a UTF-8 string (1..64 bytes) into a scannable ISO/IEC 18004 QR Code (ECC Level M).
bool qrcode_encode_text(const char *text, QrCode *out);

static inline bool qrcode_get_module(const QrCode *qr, int x, int y)
{
	if (!qr || x < 0 || y < 0 || x >= qr->size || y >= qr->size)
		return false;
	return qr->modules[y * qr->size + x] != 0;
}

#ifdef __cplusplus
}
#endif

#endif
