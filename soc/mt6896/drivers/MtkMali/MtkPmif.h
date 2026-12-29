#pragma once
/* MT6896 PJH110 PMIF stub: on MT6896 the GPUEB bring-up path in Pjh110Gpueb.cpp
 * owns the PMIF SPMI GPU rails (MT6368 VBUCK2 / MT6363 VBUCK4), so the legacy
 * MT6895 stack-rail helper fails closed cleanly. */

typedef int pmif_status_t;

#define PMIF_OK          0
#define PMIF_BASE        0u
#define PMIF_SID_MT6363  4u
#define PMIF_SID_MT6368  5u

static inline pmif_status_t pmif_init(void)
{
	return PMIF_OK;
}

static inline pmif_status_t pmif_read8(unsigned char sid, unsigned short address,
                                       unsigned char *value)
{
	(void)sid;
	(void)address;
	if (value) {
		*value = 0;
	}
	return -1;
}

static inline pmif_status_t pmif_write8(unsigned char sid, unsigned short address,
                                        unsigned char value)
{
	(void)sid;
	(void)address;
	(void)value;
	return -1;
}

static inline const char *pmif_status_name(pmif_status_t status)
{
	return status == PMIF_OK ? "ok" : "unavailable";
}
