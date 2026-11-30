/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WS73E_H
#define WS73E_H

#include <linux/usb.h>

int ws73e_boot(struct usb_interface *intf, unsigned int in, unsigned int out,
	       const bool *disconnected);

#endif
