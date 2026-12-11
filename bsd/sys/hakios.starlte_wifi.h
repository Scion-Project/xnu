/*
 * Galaxy S9 (STARLTE) Wi-Fi board glue, bsd/dev/starlte_wifi.c: en0's options and the start of the
 * PCIe link and brcmfmac (wifi_pcie=N), and the firmware files read from the root file system.
 */
#ifndef _SYS_HAKIOS_STARLTE_WIFI_H_
#define _SYS_HAKIOS_STARLTE_WIFI_H_

#include <sys/cdefs.h>
#include <stdint.h>

__BEGIN_DECLS

void starlte_wifi_init(void);                   /* wifi_pcie=N: en0's options, then the link and brcmfmac */
/* a radio file from a directory of the root file system (hakios_image_file, starlte_fw.c, asks here); NULL at once without wifi_pcie=N */
const uint8_t *starlte_wifi_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_WIFI_H_ */
