// libchiaki was written for Mbed TLS 2.28; this build uses 3.6 (still maintained).
// Force-included before every libchiaki source.
#ifndef LANPLAY_MBEDTLS_COMPAT_H
#define LANPLAY_MBEDTLS_COMPAT_H
// 3.x made struct fields private; libchiaki reads a few (the ECDH group and keys).
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
// ...and keeps them at the top of mbedtls_ecdh_context only in the "legacy" layout, which 3.6
// still uses when restartable ECP is on. The Mbed TLS build gets the same define.
#define MBEDTLS_ECP_RESTARTABLE
#include <mbedtls/gcm.h>
// 2.x: starts(ctx, mode, iv, iv_len, add, add_len). 3.x: starts(ctx, mode, iv, iv_len) + update_ad.
static inline int lanplay_gcm_starts(mbedtls_gcm_context *ctx, int mode, const unsigned char *iv, size_t iv_len,
                                     const unsigned char *add, size_t add_len)
{
	int r = (mbedtls_gcm_starts)(ctx, mode, iv, iv_len);
	if(r == 0 && add && add_len)
		r = mbedtls_gcm_update_ad(ctx, add, add_len);
	return r;
}
#define mbedtls_gcm_starts(ctx, mode, iv, iv_len, add, add_len) lanplay_gcm_starts(ctx, mode, iv, iv_len, add, add_len)
#endif
