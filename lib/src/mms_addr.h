/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */

#ifndef MMS_ADDR_H
#define MMS_ADDR_H

#include <glib.h>

/*
 * Makes sure that the MMS interface has an IPv4 address for the duration
 * of the transfer. Returns NULL if the interface already has one.
 */
typedef struct mms_addr MMSAddr;

MMSAddr*
mms_addr_new(
    const char* netif,
    const char* addr);

MMSAddr*
mms_addr_ref(
    MMSAddr* addr);

void
mms_addr_unref(
    MMSAddr* addr);

#endif /* MMS_ADDR_H */

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
