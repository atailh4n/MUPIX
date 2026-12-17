// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/io.h>
#include <kernel/time.h>

/*
 * i386 platform time hooks.
 *
 * The only clock source is the CMOS/MC146818 RTC behind ports 0x70/0x71.
 * It is read once at boot; QEMU (and most PC firmware) keeps it in UTC,
 * and MUPIX treats it as UTC (there is no timezone database).
 *
 * There is no calibrated free-running counter for sub-tick time here:
 * rdtsc exists but its frequency is not measured and is not guaranteed
 * invariant across CPUs, and the PIT is owned by the tick source.  The
 * resolution is therefore one 100 Hz tick (10 ms), documented in
 * kernel/include/kernel/time.h.
 */

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

#define CMOS_SEC      0x00
#define CMOS_MIN      0x02
#define CMOS_HOUR     0x04
#define CMOS_DAY      0x07
#define CMOS_MONTH    0x08
#define CMOS_YEAR     0x09
#define CMOS_CENTURY  0x32
#define CMOS_STATUS_A 0x0A
#define CMOS_STATUS_B 0x0B

static uint8_t cmos_read(uint8_t reg)
{
    outb(CMOS_ADDR, reg);
    return inb(CMOS_DATA);
}

static int cmos_update_in_progress(void)
{
    return (cmos_read(CMOS_STATUS_A) & 0x80) != 0;
}

/* Wait for the RTC to leave its update cycle; 0 on success. */
static int cmos_wait_ready(void)
{
    /* ~1 ms worth of port reads is far more than one update cycle. */
    for (int i = 0; i < 100000; i++)
    {
        if (!cmos_update_in_progress())
            return 0;
        inb(CMOS_ADDR); /* small delay between reads */
    }
    return -1;
}

static uint8_t bcd_to_bin(uint8_t v)
{
    return (uint8_t)((v & 0x0F) + ((v >> 4) * 10));
}

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    return era * 146097 + (int64_t)doe - 719468;
}

int64_t arch_time_rtc_epoch(void)
{
    uint8_t sec, min, hour, day, month, year, century;
    uint8_t status_b;

    /* A torn read across an update is retried; the RTC updates at 1 Hz. */
    for (int attempt = 0; attempt < 3; attempt++)
    {
        if (cmos_wait_ready() != 0)
            return -1;

        sec = cmos_read(CMOS_SEC);
        min = cmos_read(CMOS_MIN);
        hour = cmos_read(CMOS_HOUR);
        day = cmos_read(CMOS_DAY);
        month = cmos_read(CMOS_MONTH);
        year = cmos_read(CMOS_YEAR);
        century = cmos_read(CMOS_CENTURY);
        status_b = cmos_read(CMOS_STATUS_B);

        if (cmos_wait_ready() != 0)
            return -1;

        /* No update happened while we were reading: the values belong
         * to one second. */
        if (cmos_read(CMOS_SEC) == sec)
            break;
        if (attempt == 2)
            return -1;
    }

    /* Status B: bit 2 = binary (else BCD), bit 1 = 24-hour (else 12). */
    const int binary = (status_b & 0x04) != 0;
    const int hour_24 = (status_b & 0x02) != 0;

    if (!binary)
    {
        sec = bcd_to_bin(sec);
        min = bcd_to_bin(min);
        day = bcd_to_bin(day);
        month = bcd_to_bin(month);
        year = bcd_to_bin(year);
        century = bcd_to_bin(century);
    }

    if (hour_24)
    {
        hour = (uint8_t)(hour & 0x7F);
        if (!binary)
            hour = bcd_to_bin(hour);
    }
    else
    {
        /* 12-hour mode: bit 7 is PM, and 12 AM is 0 / 12 PM is 12. */
        const int pm = (hour & 0x80) != 0;

        hour = (uint8_t)(hour & 0x7F);
        if (!binary)
            hour = bcd_to_bin(hour);
        if (pm && hour != 12)
            hour = (uint8_t)(hour + 12);
        else if (!pm && hour == 12)
            hour = 0;
    }

    /* Century register when the firmware provides one, else a pivot:
     * two-digit years below 70 are 2000+, the rest 1900+. */
    int full_year;
    if (century >= 19 && century <= 22)
        full_year = century * 100 + year;
    else
        full_year = (year < 70 ? 2000 : 1900) + year;

    if (month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || min > 59 || sec > 59)
        return -1;

    const int64_t days = days_from_civil(full_year, month, day);

    return days * 86400 + hour * 3600 + min * 60 + sec;
}

uint64_t arch_time_counter(void)
{
    return 0;
}

uint64_t arch_time_counter_hz(void)
{
    return 0;
}
