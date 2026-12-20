#ifndef EASYTIER_TOKEN_H
#define EASYTIER_TOKEN_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* EasyTier network-wide share token (must stay byte-identical to the macOS
 * ETAccess.deriveShareToken contract):
 *
 *   token = Crockford6( SHA-256("tailremote/easytier/" + name + "/" + secret)[0:30bit] )
 *
 * 6 characters from the same Crockford alphabet as Direct Network short
 * tokens, so /t/<token> bootstraps, QR links and the normalizer work unchanged.
 */

/* out must hold at least 7 bytes. */
bool et_derive_share_token(const char *network_name, const char *network_secret, char *out);

/* Extract network_name / network_secret string values from the easytier TOML
 * config blob reported by `easytier-cli node info`. Returns false when either
 * value is missing or empty. Caps: name >= 128, secret >= 128 bytes. */
bool et_parse_network_identity(const char *config,
                               char *name, size_t name_cap,
                               char *secret, size_t secret_cap);

#ifdef __cplusplus
}
#endif

#endif /* EASYTIER_TOKEN_H */
