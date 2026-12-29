#pragma once
/* sntp shim — LIVE variant: net_task_step's weekly SNTP duty. The
 * harness host clock IS the SNTP clock (the live test needs real time
 * for the §10 replay windows). Stubs in live_stubs.c. */
void sntp_stop(void);
void sntp_setservername(int idx, const char *server);
void sntp_init(void);
