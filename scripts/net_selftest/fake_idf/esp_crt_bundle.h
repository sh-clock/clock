#pragma once
/* esp_crt_bundle shim — the fake http client never opens TLS */
void esp_crt_bundle_attach(void);
