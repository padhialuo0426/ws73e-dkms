/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WS73E_H
#define WS73E_H

#include <linux/usb.h>

int ws73e_bulk_msg(struct usb_device *usb, const bool *dead, unsigned int pipe,
		  void *buffer, int len, int *actual, int timeout);
int ws73e_boot(struct usb_interface *intf, unsigned int in, unsigned int out,
	       const bool *disconnected);

#endif
