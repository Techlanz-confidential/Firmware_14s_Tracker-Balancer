#ifndef IBIS_WATCHDOG_H
#define IBIS_WATCHDOG_H

#define WATCHDOG_TIMEOUT_MS 20000u

void Watchdog_Init(void);
void Watchdog_Feed(void);

#endif
