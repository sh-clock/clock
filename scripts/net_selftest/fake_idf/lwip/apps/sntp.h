#pragma once
/* lwip/apps/sntp shim — declarations only (SNTP duty is not driven) */
void sntp_stop(void);
void sntp_init(void);
void sntp_setservername(unsigned int idx, const char *server);
