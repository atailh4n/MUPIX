/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_ATA_H
#define ARCH_ATA_H

#include <stdint.h>

/**
 * ATA PIO driver (i386).
 *
 * Probes both IDE channels (primary and secondary, master and slave) with
 * IDENTIFY DEVICE and registers every plain ATA disk it finds with the
 * generic block layer as hda/hdb/hdc/hdd.  Transfers are polled PIO:
 * no IRQ handler and no interrupt setup are involved.
 */
void ata_init(void);

#endif /* ARCH_ATA_H */
