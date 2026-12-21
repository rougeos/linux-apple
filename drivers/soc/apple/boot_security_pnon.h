/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _APPLE_SEP_BOOT_SECURITY_PNON_H
#define _APPLE_SEP_BOOT_SECURITY_PNON_H

#include <linux/types.h>
#include <linux/kconfig.h>

#define AURORA_BOOT_SEC_PNON_DIGEST_LEN	48

#if IS_REACHABLE(CONFIG_APPLE_AURORA_BOOT_SECURITY)
void aurora_boot_security_set_pnon_digest(const u8 *digest, size_t len);
#else
static inline void aurora_boot_security_set_pnon_digest(const u8 *digest,
							size_t len)
{
}
#endif

#endif /* _APPLE_SEP_BOOT_SECURITY_PNON_H */
