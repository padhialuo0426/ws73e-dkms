// SPDX-License-Identifier: GPL-2.0-only
/* WS73 E ROM protocol and RAM layout from WS73 Linux SDK 1.10.113. */
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "ws73e.h"

#define WS73E_ROM_TIMEOUT_MS 1000
#define WS73E_ROM_CHUNK SZ_32K
#define WS73E_IMAGE_HEADER 64

struct ws73e_rom {
	struct usb_device *usb;
	const bool *disconnected;
	unsigned int in;
	unsigned int out;
	u8 *buffer;
};

static int ws73e_rom_write(struct ws73e_rom *rom, const void *data, size_t len)
{
	int actual, ret;

	if (READ_ONCE(*rom->disconnected))
		return -ENODEV;
	memcpy(rom->buffer, data, len);
	ret = ws73e_bulk_msg(rom->usb, rom->disconnected, rom->out, rom->buffer, len,
			     &actual, WS73E_ROM_TIMEOUT_MS);
	return ret ?: (actual == len ? 0 : -EIO);
}

static int ws73e_rom_exchange(struct ws73e_rom *rom, const void *data,
			      size_t len, const char *expected)
{
	size_t size = strlen(expected);
	int actual, ret;

	ret = ws73e_rom_write(rom, data, len);
	if (ret)
		return ret;
	ret = ws73e_bulk_msg(rom->usb, rom->disconnected, rom->in, rom->buffer, 512,
			     &actual, WS73E_ROM_TIMEOUT_MS);
	if (ret)
		return ret;
	return actual >= size && !memcmp(rom->buffer, expected, size) ? 0 : -EPROTO;
}

static int ws73e_load_image(struct ws73e_rom *rom, struct device *dev,
			   const char *name, u32 address, size_t max_size)
{
	const struct firmware *fw;
	size_t size, offset = 0;
	int ret;

	ret = request_firmware(&fw, name, dev);
	if (ret)
		return ret;
	if (fw->size <= WS73E_IMAGE_HEADER ||
	    fw->size - WS73E_IMAGE_HEADER > max_size) {
		ret = -EINVAL;
		goto out;
	}

	size = fw->size - WS73E_IMAGE_HEADER;
	while (offset < size) {
		char command[64];
		size_t chunk = min_t(size_t, WS73E_ROM_CHUNK, size - offset);
		/* ROM stage values: first, middle, last, single. */
		unsigned int stage = offset ? 1 : 0;

		if (offset + chunk == size)
			stage = offset ? 2 : 3;
		snprintf(command, sizeof(command), "FILES 1 0x%zx 0x%zx 0x%x ",
			 (size_t)address + offset, chunk, stage);
		ret = ws73e_rom_exchange(rom, command, strlen(command), "READY");
		if (ret)
			goto out;
		usleep_range(5000, 5200);
		ret = ws73e_rom_exchange(rom, fw->data + WS73E_IMAGE_HEADER + offset,
					 chunk, "FILES OK");
		if (ret)
			goto out;
		offset += chunk;
	}
out:
	release_firmware(fw);
	return ret;
}

int ws73e_boot(struct usb_interface *intf, unsigned int in, unsigned int out,
	       const bool *disconnected)
{
	/* RAM2/3 and RAM4 calibration allocation, UART configuration and XO trim
	 * for the SDK USB E profile. These are volatile SoC registers.
	 */
	static const struct { u32 address, value; } registers[] = {
		{ 0x40017750, 0x33 }, { 0x40017790, 0 },
		{ 0x40017794, 0 }, { 0x4001775c, 0x430000 },
		{ 0x40017760, 0x438000 }, { 0x40017750, 0x3f },
		{ 0x40017750, 0x2f }, { 0x40017798, 0 },
		{ 0x40017764, 0x440000 }, { 0x40017750, 0x3f },
		{ 0x40019414, 1 }, { 0x40019408, 0x083c },
	};
	static const struct { const char *name; u32 address; size_t limit; } images[] = {
		{ "ws73e/ws73.bin", 0x400000, 0x30000 },
		{ "ws73e/wifi_cali.bin", 0x430000, SZ_32K },
		{ "ws73e/btc_cali.bin", 0x440000, SZ_32K },
	};
	struct usb_device *usb = interface_to_usbdev(intf);
	struct ws73e_rom rom = {
		.usb = usb,
		.disconnected = disconnected,
		.in = usb_rcvbulkpipe(usb, in),
		.out = usb_sndbulkpipe(usb, out),
	};
	int i, ret;

	rom.buffer = kmalloc(WS73E_ROM_CHUNK, GFP_KERNEL);
	if (!rom.buffer)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(registers); i++) {
		char command[48];

		snprintf(command, sizeof(command), "WRITEM 4 0x%x %u ",
			 registers[i].address, registers[i].value);
		ret = ws73e_rom_exchange(&rom, command, strlen(command), "WRITEM OK");
		if (ret) {
			dev_err(&intf->dev, "ROM register %#x failed: %d\n",
				registers[i].address, ret);
			goto out;
		}
	}
	for (i = 0; i < ARRAY_SIZE(images); i++) {
		ret = ws73e_load_image(&rom, &intf->dev, images[i].name,
				       images[i].address, images[i].limit);
		if (ret) {
			dev_err(&intf->dev, "firmware %s failed: %d\n", images[i].name, ret);
			goto out;
		}
	}
	/* QUIT causes the ROM interface to disappear and firmware to enumerate. */
	ret = ws73e_rom_write(&rom, "QUIT ", 5);
	if (!ret)
		dev_info(&intf->dev, "firmware transferred, waiting for USB enumeration\n");
out:
	kfree(rom.buffer);
	return ret;
}
