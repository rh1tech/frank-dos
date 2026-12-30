/* The QSPI bus (qmi.c) */
#ifndef QMI_H
#define QMI_H
#include <stdbool.h>
/* before core 1 runs: flash takes no command for each read from here on. false: as before */
bool qmi_flash_short(void);
void qmi_report(const char *arg);       /* ~C qmi~ */
#endif
