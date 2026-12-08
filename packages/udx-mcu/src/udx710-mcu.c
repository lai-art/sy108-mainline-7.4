// SPDX-License-Identifier: GPL-2.0-only
/*
 * Userspace control, Flash backup, and LDROM IAP update tool for SY108 MCU.
 *
 * Talks to /dev/sy108_mcu (provided by drivers/misc/sy108_mcu.ko) and sysfs.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "sy108_mcu_uapi.h"

#define CS32_APROM_LIMIT     0xEC00U /* Reserve 0xEC00+ (LDROM boot flag & data) */
#define CS32_FLASH_END       0x10000U
#define CS32_CONFIG_BASE     0x300000U
#define CS32_CONFIG_END      0x300010U
#define IHEX_MAX_DATA        16U

struct ihex_line_bin {
	uint8_t len;
	uint16_t addr;
	uint8_t type;
	uint8_t data[16];
	uint8_t cksum;
};

static uint8_t mcu_sum8(const uint8_t *buf, size_t len)
{
	uint32_t s = 0;
	size_t i;

	for (i = 0; i < len; i++)
		s += buf[i];
	return (uint8_t)(s & 0xffU);
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int parse_hex_byte(const char *s, uint8_t *out)
{
	int hi = hex_nibble(s[0]);
	int lo = hex_nibble(s[1]);

	if (hi < 0 || lo < 0)
		return -EINVAL;
	*out = (uint8_t)((hi << 4) | lo);
	return 0;
}

static int parse_ihex_line(const char *raw, struct ihex_line_bin *rec)
{
	char line[128];
	size_t len, i;
	uint8_t sum = 0, byte_val = 0;

	if (!raw)
		return -EINVAL;
	snprintf(line, sizeof(line), "%s", raw);
	len = strlen(line);
	while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' ||
			   line[len - 1] == ' ' || line[len - 1] == '\t'))
		line[--len] = '\0';

	if (len == 0)
		return 1; /* Empty line */
	if (line[0] != ':' || len < 11 || ((len - 1) & 1) != 0)
		return -EINVAL;
	if (parse_hex_byte(line + 1, &rec->len) < 0)
		return -EINVAL;
	if (rec->len > IHEX_MAX_DATA)
		return -ERANGE;
	if (len != (size_t)(11 + rec->len * 2))
		return -EINVAL;

	if (parse_hex_byte(line + 3, &byte_val) < 0)
		return -EINVAL;
	rec->addr = (uint16_t)byte_val << 8;
	if (parse_hex_byte(line + 5, &byte_val) < 0)
		return -EINVAL;
	rec->addr |= byte_val;
	if (parse_hex_byte(line + 7, &rec->type) < 0)
		return -EINVAL;

	sum = (uint8_t)(rec->len + (rec->addr >> 8) + (rec->addr & 0xffU) +
			rec->type);
	for (i = 0; i < rec->len; i++) {
		if (parse_hex_byte(line + 9 + i * 2, &rec->data[i]) < 0)
			return -EINVAL;
		sum = (uint8_t)(sum + rec->data[i]);
	}
	if (parse_hex_byte(line + 9 + rec->len * 2, &rec->cksum) < 0)
		return -EINVAL;
	sum = (uint8_t)(sum + rec->cksum);
	if (sum != 0)
		return -EBADMSG;
	return 0;
}

static void build_iap_header(uint8_t frame[64], uint8_t cmd)
{
	memset(frame, 0, 64);
	frame[0] = 0xaa;
	frame[1] = 0x40;
	frame[2] = 0x00;
	frame[3] = cmd;
	frame[4] = 0xff;
	frame[5] = 0x01;
}

static void build_iap_data_frame(uint8_t frame[64], uint16_t ext_addr,
				 const struct ihex_line_bin *rec)
{
	build_iap_header(frame, SY108_MCU_IAP_DATA);
	frame[6] = (uint8_t)(rec->addr & 0xffU);
	frame[7] = (uint8_t)(rec->addr >> 8);
	frame[8] = (uint8_t)(ext_addr & 0xffU);
	frame[9] = (uint8_t)(ext_addr >> 8);
	frame[10] = rec->len;
	frame[11] = 0x00;
	if (rec->len > 0)
		memcpy(&frame[12], rec->data, rec->len);
	frame[63] = mcu_sum8(frame, 63);
}

static void build_iap_finish_frame(uint8_t frame[64], uint32_t ver_checksum,
				   uint32_t hex_data_len)
{
	build_iap_header(frame, SY108_MCU_IAP_FINISH);
	frame[6] = (uint8_t)(ver_checksum & 0xffU);
	frame[7] = (uint8_t)((ver_checksum >> 8) & 0xffU);
	frame[8] = (uint8_t)((ver_checksum >> 16) & 0xffU);
	frame[9] = (uint8_t)((ver_checksum >> 24) & 0xffU);
	frame[10] = (uint8_t)(hex_data_len & 0xffU);
	frame[11] = (uint8_t)((hex_data_len >> 8) & 0xffU);
	frame[12] = (uint8_t)((hex_data_len >> 16) & 0xffU);
	frame[13] = (uint8_t)((hex_data_len >> 24) & 0xffU);
	frame[14] = 0x5a; /* Stop frame marker */
	frame[63] = mcu_sum8(frame, 63);
}

static void build_iap_reset_frame(uint8_t frame[64])
{
	/* Mirror mg_mcu_end_upgrade @ 0x4088a8: cmd=0x5a, frame[5]=0x5a resets MCU to APROM. */
	build_iap_header(frame, 0x5aU);
	frame[5] = 0x5aU;
	frame[63] = mcu_sum8(frame, 63);
}

static const char *iap_status_str(uint8_t st)
{
	switch (st) {
	case SY108_MCU_IAP_STA_OK:
		return "OK";
	case SY108_MCU_IAP_STA_CHECK_ERR:
		return "STA_CHECK_ERR";
	case SY108_MCU_IAP_STA_CMD_ERR:
		return "STA_CMD_TYPE_ERR";
	case SY108_MCU_IAP_STA_MODE_ERR:
		return "STA_UPGRADE_MODE_ERR";
	case SY108_MCU_IAP_STA_WRITE_ERR:
		return "STA_WRITE_DATA_ERR";
	default:
		return "STA_UNKNOWN_ERR";
	}
}

static const char *role_str(uint8_t r)
{
	switch (r) {
	case SY108_MCU_USB_ROLE_HOST:
		return "host";
	case SY108_MCU_USB_ROLE_DEVICE:
		return "device";
	default:
		return "none";
	}
}

static const char *port_str(uint8_t p, int for_pref)
{
	switch (p) {
	case SY108_MCU_PORT_A:
		return "outer-A";
	case SY108_MCU_PORT_B:
		return "inner-B";
	default:
		return for_pref ? "auto" : "none";
	}
}

static int parse_port_arg(const char *s, uint8_t *port)
{
	if (!strcmp(s, "auto")) {
		*port = SY108_MCU_PORT_AUTO;
		return 0;
	}
	if (!strcmp(s, "a") || !strcmp(s, "outer") ||
	    !strcmp(s, "outer-a") || !strcmp(s, "typeca")) {
		*port = SY108_MCU_PORT_A;
		return 0;
	}
	if (!strcmp(s, "b") || !strcmp(s, "inner") ||
	    !strcmp(s, "inner-b") || !strcmp(s, "typecb") ||
	    !strcmp(s, "phone")) {
		*port = SY108_MCU_PORT_B;
		return 0;
	}
	return -1;
}

static int open_mcu_dev(void)
{
	int fd = open(SY108_MCU_DEV_PATH, O_RDWR);

	if (fd < 0) {
		fprintf(stderr, "Failed to open %s: %s\n",
			SY108_MCU_DEV_PATH, strerror(errno));
		return -errno;
	}
	return fd;
}

static int cmd_xfer(int fd, uint8_t minor, uint8_t expected_rsp,
		    const uint8_t *tx, uint8_t tx_len,
		    uint8_t *rx, uint8_t rx_len, uint32_t timeout_ms)
{
	struct sy108_mcu_cmd_xfer x;

	memset(&x, 0, sizeof(x));
	x.minor = minor;
	x.expected_rsp = expected_rsp;
	x.tx_len = tx_len;
	x.expected_rx_len = rx_len;
	x.timeout_ms = timeout_ms;
	if (tx && tx_len)
		memcpy(x.tx_data, tx, tx_len);

	if (ioctl(fd, SY108_MCU_IOC_CMD, &x) < 0)
		return -errno;
	if (rx && rx_len)
		memcpy(rx, x.rx_data, rx_len);
	return 0;
}

static int iap_xfer_len(int fd, const uint8_t *tx, uint8_t tx_len,
			uint8_t *rx, uint8_t expected_rx_len,
			uint32_t timeout_ms, uint8_t *out_got)
{
	struct sy108_mcu_iap_xfer x;
	int ret = 0;

	memset(&x, 0, sizeof(x));
	if (tx && tx_len)
		memcpy(x.tx_data, tx, tx_len);
	x.tx_len = tx_len;
	x.expected_rx_len = expected_rx_len;
	x.timeout_ms = timeout_ms;

	if (ioctl(fd, SY108_MCU_IOC_IAP_XFER, &x) < 0)
		ret = -errno;
	if (out_got)
		*out_got = x.actual_rx_len;
	if (rx && x.actual_rx_len)
		memcpy(rx, x.rx_data, x.actual_rx_len);
	return ret;
}

static int iap_xfer(int fd, const uint8_t tx[64], uint8_t *rx,
		    uint8_t expected_rx_len, uint32_t timeout_ms)
{
	return iap_xfer_len(fd, tx, 64, rx, expected_rx_len, timeout_ms, NULL);
}

static void build_iap_preserve_finish_frame(uint8_t frame[64])
{
	/*
	 * LDROM cmd=0x03 with frame[5]=0x00 preserves existing [0xEC00..0xEC18]
	 * metadata/OTP while resetting the 0xEC1A active-IAP flag back to 0xFF
	 * so subsequent 0x5A reset returns cleanly to APROM.
	 */
	build_iap_header(frame, SY108_MCU_IAP_FINISH);
	frame[5] = 0x00U;
	frame[14] = 0x5a;
	frame[63] = mcu_sum8(frame, 63);
}

static int iap_reset_mcu(int fd)
{
	uint8_t tx[64], rx[64];
	int attempt, ret = -1;

	build_iap_reset_frame(tx);
	for (attempt = 0; attempt < 3; attempt++) {
		memset(rx, 0, sizeof(rx));
		ret = iap_xfer(fd, tx, rx, 6, 2000);
		if (ret == 0 && rx[4] == SY108_MCU_IAP_STA_OK)
			return 0;
	}
	return ret < 0 ? ret : -EIO;
}

static int iap_finish_preserve_and_reset(int fd)
{
	uint8_t tx[64], rx[64];

	build_iap_preserve_finish_frame(tx);
	memset(rx, 0, sizeof(rx));
	(void)iap_xfer(fd, tx, rx, 6, 2000);
	return iap_reset_mcu(fd);
}

static int cmd_info(void)
{
	struct sy108_mcu_info info;
	uint8_t ver[65];
	uint8_t role_rsp[4];
	int fd = open_mcu_dev();
	int ret;

	if (fd < 0)
		return 1;

	memset(&info, 0, sizeof(info));
	if (ioctl(fd, SY108_MCU_IOC_GET_INFO, &info) < 0) {
		perror("SY108_MCU_IOC_GET_INFO");
		close(fd);
		return 1;
	}

	memset(ver, 0, sizeof(ver));
	ret = cmd_xfer(fd, SY108_MCU_CMD_VERSION_GET, 0x60, NULL, 0, ver, 64, 800);
	printf("version:        %s\n",
	       ret == 0 ? (const char *)ver :
	       (info.firmware_version[0] ? info.firmware_version : "unavailable"));
	if (ret == 0 && !strncmp((const char *)ver, "SY108_MCU_B2_", 13)) {
		uint16_t a3 = (uint16_t)(ver[27] | ((uint16_t)ver[28] << 8));
		uint16_t a5 = (uint16_t)(ver[29] | ((uint16_t)ver[30] << 8));
		uint16_t rbad = (uint16_t)(ver[41] | ((uint16_t)ver[42] << 8));
		uint16_t rdrop = (uint16_t)(ver[43] | ((uint16_t)ver[44] << 8));
		uint16_t tdrop = (uint16_t)(ver[45] | ((uint16_t)ver[46] << 8));

		printf("b2_diag:        A(fsm=%u rlt=%u pol=%u dev=%u pd=%u/%u) B(fsm=%u rlt=%u pol=%u dev=%u pd=%u/%u) sts=0x%02x en=0x%02x adc3=%u adc5=%u rx_bad=%u rx_drop=%u tx_drop=%u otp=%u fault=%u(vec=%u)\n",
		       ver[17], ver[18], ver[19], ver[20], ver[31], ver[36],
		       ver[21], ver[22], ver[23], ver[24], ver[32], ver[40],
		       ver[25], ver[26], a3, a5, rbad, rdrop, tdrop, ver[47],
		       ver[49], ver[48]);
	}

	memset(role_rsp, 0, sizeof(role_rsp));
	ret = cmd_xfer(fd, SY108_MCU_CMD_ROLE_EVENT, 0xe0, NULL, 0,
		       role_rsp, 4, 400);
	if (ret == 0) {
		printf("usb_role:       %s (port=%s pref=%s)\n",
		       role_str(role_rsp[0]),
		       port_str(SY108_MCU_ACTIVE_PORT(role_rsp[1]), 0),
		       port_str(SY108_MCU_TARGET_PORT(role_rsp[1]), 1));
		printf("typec_ports:    a_att=%u b_att=%u b_role=%s b_drp=%u mux=%s vbus_a=%u vbus_b=%u pd_a=%u phone=%u\n",
		       SY108_MCU_A_ATTACHED(role_rsp[1]),
		       SY108_MCU_B_ATTACHED(role_rsp[1]),
		       role_str(SY108_MCU_B_ROLE(role_rsp[2])),
		       SY108_MCU_B_DRP_EN(role_rsp[1]),
		       SY108_MCU_PA4_MUX(role_rsp[1]) ? "phone" : "modem",
		       SY108_MCU_VBUS_A(role_rsp[2]),
		       SY108_MCU_VBUS_B(role_rsp[2]),
		       SY108_MCU_A_IS_PD(role_rsp[3]),
		       SY108_MCU_PHONE_ID(role_rsp[3]));
	} else {
		printf("usb_role:       %s (cached; extended 0x0E unavailable)\n",
		       role_str(info.usb_role));
	}

	printf("stats:          valid=%llu bad=%llu tmo=%llu usb_reset=%llu role_ev=%llu\n",
	       (unsigned long long)info.valid_frames,
	       (unsigned long long)info.bad_frames,
	       (unsigned long long)info.timeouts,
	       (unsigned long long)info.usb_reset_events,
	       (unsigned long long)info.role_events);
	close(fd);
	return 0;
}

static int cmd_adc(int ch)
{
	uint8_t req[4] = { (uint8_t)ch, 0, 0, 0 };
	uint8_t rsp[4] = { 0 };
	int fd = open_mcu_dev();
	int ret;

	if (fd < 0)
		return 1;
	ret = cmd_xfer(fd, SY108_MCU_CMD_ADC_GET, 0x10, req, 4, rsp, 4, 1000);
	close(fd);
	if (ret < 0) {
		fprintf(stderr, "ADC read ch%d failed: %s\n", ch, strerror(-ret));
		return 1;
	}
	printf("adc%d=%u\n", rsp[0],
	       (unsigned int)(rsp[2] | ((unsigned int)rsp[3] << 8)));
	return 0;
}

static int cmd_gpio(int set, uint8_t pin, uint8_t val)
{
	uint8_t req[2] = { pin, val };
	uint8_t rsp[2] = { 0 };
	int fd = open_mcu_dev();
	int ret;

	if (fd < 0)
		return 1;
	ret = cmd_xfer(fd, set ? SY108_MCU_CMD_GPIO_SET : SY108_MCU_CMD_GPIO_GET,
		       set ? 0x20 : 0x30, req, 2, rsp, 2, 1000);
	close(fd);
	if (ret < 0) {
		fprintf(stderr, "GPIO %s pin %u failed: %s\n",
			set ? "set" : "get", pin, strerror(-ret));
		return 1;
	}
	printf("gpio[%u]=%u\n", rsp[0], rsp[1]);
	return 0;
}

static int cmd_role_op(uint8_t op, uint8_t arg, uint8_t port)
{
	uint8_t req[3] = { op, arg, port };
	uint8_t rsp[4] = { 0 };
	int fd = open_mcu_dev();
	int ret;

	if (fd < 0)
		return 1;
	if (op == SY108_MCU_ROLE_OP_QUERY) {
		ret = cmd_xfer(fd, SY108_MCU_CMD_ROLE_EVENT, 0xe0, NULL, 0,
			       rsp, 4, 600);
		close(fd);
		if (ret < 0) {
			fprintf(stderr, "Role query failed (stock FW?): %s\n",
				strerror(-ret));
			return 1;
		}
		printf("role=%s port=%s pref=%s a_att=%u b_att=%u b_role=%s b_drp=%u mux=%s vbus_a=%u vbus_b=%u pd=0x%02x\n",
		       role_str(rsp[0]),
		       port_str(SY108_MCU_ACTIVE_PORT(rsp[1]), 0),
		       port_str(SY108_MCU_TARGET_PORT(rsp[1]), 1),
		       SY108_MCU_A_ATTACHED(rsp[1]),
		       SY108_MCU_B_ATTACHED(rsp[1]),
		       role_str(SY108_MCU_B_ROLE(rsp[2])),
		       SY108_MCU_B_DRP_EN(rsp[1]),
		       SY108_MCU_PA4_MUX(rsp[1]) ? "phone" : "modem",
		       SY108_MCU_VBUS_A(rsp[2]),
		       SY108_MCU_VBUS_B(rsp[2]), rsp[3]);
		return 0;
	}

	ret = cmd_xfer(fd, SY108_MCU_CMD_ROLE_CTRL, 0xf0, req, 3, rsp, 4, 1200);
	close(fd);
	if (ret < 0) {
		fprintf(stderr, "Role control failed (stock FW?): %s\n",
			strerror(-ret));
		return 1;
	}
	if (rsp[0] != 0) {
		fprintf(stderr, "MCU rejected role op=%u arg=%u port=%u (status=%u)\n",
			op, arg, port, rsp[0]);
		return 1;
	}
	printf("role=%s port=%s pref=%s a_att=%u b_att=%u b_role=%s vbus_a=%u vbus_b=%u\n",
	       role_str(rsp[1]),
	       port_str(SY108_MCU_ACTIVE_PORT(rsp[2]), 0),
	       port_str(SY108_MCU_TARGET_PORT(rsp[2]), 1),
	       SY108_MCU_A_ATTACHED(rsp[2]),
	       SY108_MCU_B_ATTACHED(rsp[2]),
	       role_str(SY108_MCU_B_ROLE(rsp[3])),
	       SY108_MCU_VBUS_A(rsp[3]),
	       SY108_MCU_VBUS_B(rsp[3]));
	return 0;
}

static int iap_read_chunk(int fd, uint8_t *rx, uint8_t max_rx,
			  uint32_t timeout_ms, size_t *out_got)
{
	struct sy108_mcu_iap_xfer x;
	int ret = 0;

	memset(&x, 0, sizeof(x));
	x.tx_len = 0;
	x.expected_rx_len = max_rx;
	x.timeout_ms = timeout_ms;
	if (ioctl(fd, SY108_MCU_IOC_IAP_XFER, &x) < 0)
		ret = -errno;
	*out_got = x.actual_rx_len;
	if (rx && x.actual_rx_len)
		memcpy(rx, x.rx_data, x.actual_rx_len);
	return ret;
}

static int is_m0_vector_header(const uint8_t rx[8])
{
	uint32_t sp = (uint32_t)rx[0] | ((uint32_t)rx[1] << 8) |
		      ((uint32_t)rx[2] << 16) | ((uint32_t)rx[3] << 24);
	uint32_t rst = (uint32_t)rx[4] | ((uint32_t)rx[5] << 8) |
		       ((uint32_t)rx[6] << 16) | ((uint32_t)rx[7] << 24);

	return sp >= 0x20000400U && sp <= 0x20008000U &&
	       (rst & 1U) == 1U && rst < CS32_FLASH_END;
}

static void iap_wake_ldrom(int fd)
{
	static const uint8_t vget[7] = { 0xaa, 0x60, 0x07, 0x00, 0x06, 0x00, 0x17 };
	static const uint8_t wake[11] = {
		0xaa, 0x60, 0x0b, 0x00, 0x01, 0x04, 0x03, 0x00, 0x00, 0x00, 0x1d
	};
	uint8_t rx[64];
	uint8_t got = 0;

	/* Wakes sleeping V01/LDROM UART without sending a second IAP_ENTER. */
	(void)iap_xfer_len(fd, vget, sizeof(vget), rx, 64, 450, &got);
	if (got == 0)
		(void)iap_xfer_len(fd, wake, sizeof(wake), rx, 64, 450, &got);
}

/* Supports both stock discrete 0x05 GET_DATA and SY108-698 streaming 0x04 GET_START. */
static int iap_read_flash_image(int fd, uint8_t *dump, size_t dump_cap,
				size_t *out_bytes)
{
	uint8_t tx[64], rx[64];
	uint8_t got = 0;
	size_t total = 0;
	int ret = -ETIMEDOUT;
	int attempt;

	iap_wake_ldrom(fd);
	for (attempt = 0; attempt < 3; attempt++) {
		build_iap_header(tx, SY108_MCU_IAP_GET_START);
		tx[63] = mcu_sum8(tx, 63);
		memset(rx, 0, sizeof(rx));
		got = 0;
		ret = iap_xfer_len(fd, tx, 64, rx, 8, 800, &got);
		if (got >= 6 &&
		    ((rx[0] == 0xaa && rx[1] == 0x40 &&
		      rx[4] == SY108_MCU_IAP_STA_OK) ||
		     is_m0_vector_header(rx)))
			break;
	}

	if (got >= 6 && rx[0] == 0xaa && rx[1] == 0x40 &&
	    rx[4] == SY108_MCU_IAP_STA_OK) {
		uint32_t addr;

		for (addr = 0; addr < dump_cap; addr += 16) {
			build_iap_header(tx, SY108_MCU_IAP_GET_DATA);
			tx[6] = (uint8_t)(addr & 0xffU);
			tx[7] = (uint8_t)((addr >> 8) & 0xffU);
			tx[10] = 16;
			tx[63] = mcu_sum8(tx, 63);
			ret = iap_xfer(fd, tx, rx, 32, 1500);
			if (ret < 0 || rx[0] != 0xaa || rx[4] != SY108_MCU_IAP_STA_OK) {
				fprintf(stderr, "Read failed at 0x%04x (%s)\n",
					addr, iap_status_str(rx[4]));
				build_iap_header(tx, SY108_MCU_IAP_GET_FINISH);
				tx[63] = mcu_sum8(tx, 63);
				(void)iap_xfer(fd, tx, rx, 6, 1000);
				return -1;
			}
			memcpy(&dump[addr], &rx[12], 16);
		}
		build_iap_header(tx, SY108_MCU_IAP_GET_FINISH);
		tx[63] = mcu_sum8(tx, 63);
		(void)iap_xfer(fd, tx, rx, 6, 1000);
		*out_bytes = dump_cap;
		return 0;
	}

	if (got >= 8 && is_m0_vector_header(rx) && dump_cap >= 8) {
		memcpy(dump, rx, 8);
		total = 8;
		while (total < dump_cap) {
			size_t want = dump_cap - total;
			size_t chunk_got = 0;

			if (want > 64)
				want = 64;
			(void)iap_read_chunk(fd, &dump[total], (uint8_t)want,
					     500, &chunk_got);
			if (chunk_got == 0)
				break;
			total += chunk_got;
		}
		*out_bytes = total;
		return 0;
	}

	fprintf(stderr,
		"LDROM read start failed (ret=%d, got=%u, rx[0..4]=%02x %02x %02x %02x %02x %s); "
		"exiting IAP cleanly.\n",
		ret, got, rx[0], rx[1], rx[2], rx[3], rx[4], iap_status_str(rx[4]));
	return -1;
}

static int cmd_backup(const char *out_path)
{
	uint8_t dump[CS32_FLASH_END];
	size_t dumped = 0;
	int fd, ret;
	FILE *fp;

	fd = open_mcu_dev();
	if (fd < 0)
		return 1;

	if (ioctl(fd, SY108_MCU_IOC_IAP_ENTER) < 0) {
		perror("SY108_MCU_IOC_IAP_ENTER");
		close(fd);
		return 1;
	}

	memset(dump, 0xff, sizeof(dump));
	ret = iap_read_flash_image(fd, dump, sizeof(dump), &dumped);
	(void)iap_finish_preserve_and_reset(fd);
	(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);
	close(fd);
	if (ret < 0 || dumped == 0)
		return 1;

	fp = fopen(out_path, "wb");
	if (!fp) {
		perror(out_path);
		return 1;
	}
	if (fwrite(dump, 1, dumped, fp) != dumped) {
		perror("fwrite");
		fclose(fp);
		return 1;
	}
	fclose(fp);
	printf("Backed up %zu bytes to %s\n", dumped, out_path);
	return 0;
}

static int load_ihex_records(const char *hex_path, int allow_high,
			     int write_config, struct ihex_line_bin **out_recs,
			     uint16_t **out_ext, size_t *out_count,
			     uint32_t *out_data_len, uint32_t *out_ver_ck)
{
	FILE *fp;
	char line[128];
	struct ihex_line_bin *recs = NULL;
	uint16_t *ext_addrs = NULL;
	size_t cap = 4096, count = 0;
	uint16_t ext_addr = 0;
	uint32_t line_no = 0;
	uint32_t hex_data_len = 0;
	uint32_t ver_checksum = 0;
	int ver_idx = 0;

	fp = fopen(hex_path, "r");
	if (!fp) {
		perror(hex_path);
		return -1;
	}

	recs = calloc(cap, sizeof(*recs));
	ext_addrs = calloc(cap, sizeof(*ext_addrs));
	if (!recs || !ext_addrs) {
		free(recs);
		free(ext_addrs);
		fclose(fp);
		return -1;
	}

	while (fgets(line, sizeof(line), fp)) {
		struct ihex_line_bin rec;
		int pr;

		line_no++;
		pr = parse_ihex_line(line, &rec);
		if (pr > 0)
			continue;
		if (pr < 0) {
			fprintf(stderr, "Invalid Intel HEX at line %u\n", line_no);
			goto err;
		}

		/* Mirror stock mg_mcu_upgrade_proc: lines 10..13 checksum bytes -> ver_checksum */
		if (line_no >= 10 && line_no <= 13 && ver_idx < 4) {
			ver_checksum |= ((uint32_t)rec.cksum) << (ver_idx * 8);
			ver_idx++;
		}

		if (rec.type == 0x04) {
			if (rec.len != 2) {
				fprintf(stderr, "Bad type 04 len at line %u\n", line_no);
				goto err;
			}
			ext_addr = (uint16_t)(((uint16_t)rec.data[0] << 8) |
					      rec.data[1]);
			continue;
		}
		if (rec.type == 0x01)
			break;
		if (rec.type != 0x00)
			continue;

		{
			uint32_t full_start = ((uint32_t)ext_addr << 16) | rec.addr;
			uint32_t full_end = full_start + rec.len;
			int is_cfg = (full_start >= CS32_CONFIG_BASE &&
				      full_end <= CS32_CONFIG_END);

			if (is_cfg && !write_config)
				continue;

			if (!is_cfg) {
				uint32_t limit = allow_high ? CS32_FLASH_END :
							      CS32_APROM_LIMIT;
				if (full_end > limit) {
					fprintf(stderr,
						"Refusing address range 0x%08x..0x%08x (limit 0x%08x; preserves LDROM/flag page)\n",
						full_start, full_end, limit);
					goto err;
				}
			}
		}

		if (count == cap) {
			struct ihex_line_bin *nr;
			uint16_t *ne;

			cap *= 2;
			nr = realloc(recs, cap * sizeof(*recs));
			ne = realloc(ext_addrs, cap * sizeof(*ext_addrs));
			if (!nr || !ne) {
				recs = nr ? nr : recs;
				ext_addrs = ne ? ne : ext_addrs;
				goto err;
			}
			recs = nr;
			ext_addrs = ne;
		}
		recs[count] = rec;
		ext_addrs[count] = ext_addr;
		count++;
		hex_data_len += rec.len;
	}
	fclose(fp);

	if (count == 0 || hex_data_len == 0) {
		fprintf(stderr, "No flashable data records in %s\n", hex_path);
		free(recs);
		free(ext_addrs);
		return -1;
	}

	*out_recs = recs;
	*out_ext = ext_addrs;
	*out_count = count;
	*out_data_len = hex_data_len;
	*out_ver_ck = ver_checksum;
	return 0;

err:
	free(recs);
	free(ext_addrs);
	fclose(fp);
	return -1;
}

static int verify_iap_records(int fd, const struct ihex_line_bin *recs,
			      const uint16_t *ext_addrs, size_t count,
			      uint32_t *verified_bytes)
{
	uint8_t dump[CS32_FLASH_END];
	size_t dumped = 0, i;
	uint32_t total = 0;

	memset(dump, 0xff, sizeof(dump));
	if (iap_read_flash_image(fd, dump, sizeof(dump), &dumped) < 0)
		return -1;

	for (i = 0; i < count; i++) {
		uint32_t full_start = ((uint32_t)ext_addrs[i] << 16) |
				      recs[i].addr;
		uint8_t j;

		if (full_start >= CS32_FLASH_END || recs[i].len == 0)
			continue;
		if (full_start + recs[i].len > dumped) {
			fprintf(stderr,
				"Verify range 0x%04x..0x%04x beyond dumped %zu bytes\n",
				full_start, full_start + recs[i].len, dumped);
			return -1;
		}
		for (j = 0; j < recs[i].len; j++) {
			if (dump[full_start + j] != recs[i].data[j]) {
				fprintf(stderr,
					"Verify mismatch at 0x%04x: got=0x%02x expected=0x%02x\n",
					full_start + j, dump[full_start + j],
					recs[i].data[j]);
				return -1;
			}
		}
		total += recs[i].len;
	}

	*verified_bytes = total;
	return 0;
}

static int cmd_verify(const char *hex_path, int allow_high)
{
	struct ihex_line_bin *recs = NULL;
	uint16_t *ext_addrs = NULL;
	size_t count = 0;
	uint32_t hex_data_len = 0, ver_checksum = 0, verified = 0;
	int fd, ret;

	if (load_ihex_records(hex_path, allow_high, 0, &recs, &ext_addrs,
			      &count, &hex_data_len, &ver_checksum) < 0)
		return 1;

	fd = open_mcu_dev();
	if (fd < 0) {
		free(recs);
		free(ext_addrs);
		return 1;
	}

	if (ioctl(fd, SY108_MCU_IOC_IAP_ENTER) < 0) {
		perror("SY108_MCU_IOC_IAP_ENTER");
		close(fd);
		free(recs);
		free(ext_addrs);
		return 1;
	}

	ret = verify_iap_records(fd, recs, ext_addrs, count, &verified);
	(void)iap_finish_preserve_and_reset(fd);
	(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);
	close(fd);
	free(recs);
	free(ext_addrs);
	if (ret < 0)
		return 1;

	printf("MCU verify succeeded (%u APROM bytes matched)\n", verified);
	return 0;
}

static int cmd_flash(const char *hex_path, int dry_run, int allow_high,
		     int write_config, int do_verify)
{
	struct ihex_line_bin *recs = NULL;
	uint16_t *ext_addrs = NULL;
	size_t count = 0, i;
	uint32_t hex_data_len = 0;
	uint32_t ver_checksum = 0;
	uint32_t verified = 0;
	uint8_t tx[64], rx[64];
	int fd, ret;

	if (load_ihex_records(hex_path, allow_high, write_config, &recs,
			      &ext_addrs, &count, &hex_data_len,
			      &ver_checksum) < 0)
		return 1;

	printf("Parsed %zu frames (%u bytes, ver_checksum=0x%08x)\n",
	       count, hex_data_len, ver_checksum);
	if (dry_run) {
		build_iap_data_frame(tx, ext_addrs[0], &recs[0]);
		printf("dry-run first frame header: %02x %02x %02x %02x %02x %02x addr=%02x%02x.%02x%02x len=%u cksum=%02x\n",
		       tx[0], tx[1], tx[2], tx[3], tx[4], tx[5],
		       tx[9], tx[8], tx[7], tx[6], tx[10], tx[63]);
		free(recs);
		free(ext_addrs);
		return 0;
	}

	fd = open_mcu_dev();
	if (fd < 0) {
		free(recs);
		free(ext_addrs);
		return 1;
	}

	if (ioctl(fd, SY108_MCU_IOC_IAP_ENTER) < 0) {
		perror("SY108_MCU_IOC_IAP_ENTER");
		close(fd);
		free(recs);
		free(ext_addrs);
		return 1;
	}

	/* 1. Start frame (triggers LDROM APROM erase; SY108-698 returns 6-byte ACK) */
	iap_wake_ldrom(fd);
	for (i = 0; i < 3; i++) {
		uint8_t got = 0;

		build_iap_header(tx, SY108_MCU_IAP_START);
		tx[63] = mcu_sum8(tx, 63);
		memset(rx, 0, sizeof(rx));
		ret = iap_xfer_len(fd, tx, 64, rx, 6, 2500, &got);
		if (got >= 6 && rx[0] == 0xaa && rx[4] == SY108_MCU_IAP_STA_OK) {
			ret = 0;
			break;
		}
		usleep(200000);
	}
	if (ret < 0 || rx[4] != SY108_MCU_IAP_STA_OK) {
		fprintf(stderr, "IAP START failed: ret=%d status=%s\n",
			ret, iap_status_str(rx[4]));
		(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);
		close(fd);
		free(recs);
		free(ext_addrs);
		return 1;
	}

	/* 2. Data frames */
	for (i = 0; i < count; i++) {
		int attempt;

		build_iap_data_frame(tx, ext_addrs[i], &recs[i]);
		for (attempt = 0; attempt < 3; attempt++) {
			memset(rx, 0, sizeof(rx));
			ret = iap_xfer(fd, tx, rx, 6, 1500);
			if (ret == 0 && rx[4] == SY108_MCU_IAP_STA_OK)
				break;
		}
		if (ret < 0 || rx[4] != SY108_MCU_IAP_STA_OK) {
			fprintf(stderr,
				"IAP DATA failed at frame %zu/%zu: ret=%d %s\n",
				i + 1, count, ret, iap_status_str(rx[4]));
			(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);
			close(fd);
			free(recs);
			free(ext_addrs);
			return 1;
		}
	}

	/* 3. Stop frame (writes length/checksum) */
	build_iap_finish_frame(tx, ver_checksum, hex_data_len);
	memset(rx, 0, sizeof(rx));
	ret = iap_xfer(fd, tx, rx, 6, 2000);
	if (ret < 0 || rx[4] != SY108_MCU_IAP_STA_OK) {
		(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);
		close(fd);
		free(recs);
		free(ext_addrs);
		fprintf(stderr, "IAP FINISH failed: ret=%d %s\n",
			ret, iap_status_str(rx[4]));
		return 1;
	}

	/* 4. Reset MCU frame (causes LDROM to jump to APROM) */
	ret = iap_reset_mcu(fd);
	(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);

	if (ret < 0) {
		close(fd);
		free(recs);
		free(ext_addrs);
		fprintf(stderr, "IAP RESET MCU failed: ret=%d (%s)\n",
			ret, strerror(-ret));
		return 1;
	}

	if (do_verify) {
		usleep(400000);
		if (ioctl(fd, SY108_MCU_IOC_IAP_ENTER) < 0) {
			perror("SY108_MCU_IOC_IAP_ENTER (verify)");
			close(fd);
			free(recs);
			free(ext_addrs);
			return 1;
		}
		ret = verify_iap_records(fd, recs, ext_addrs, count, &verified);
		(void)iap_finish_preserve_and_reset(fd);
		(void)ioctl(fd, SY108_MCU_IOC_IAP_EXIT);
		if (ret < 0) {
			close(fd);
			free(recs);
			free(ext_addrs);
			return 1;
		}
		printf("MCU verify succeeded (%u APROM bytes matched)\n",
		       verified);
	}

	close(fd);
	free(recs);
	free(ext_addrs);
	printf("MCU firmware update succeeded (%u bytes written)\n", hex_data_len);
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: udx710-mcu <command> [args]\n"
		"  info                                      Show MCU version, Type-C role & stats\n"
		"  adc <0..5>                                Read raw MCU ADC channel\n"
		"  gpio-get <pin>                            Read MCU GPIO pin\n"
		"  gpio-set <pin> <0|1>                      Set MCU GPIO pin (0x02)\n"
		"  role [status|auto|drp|host|device|dr_swap|pr_swap] [auto|a|outer|b|inner]\n"
		"                                            Query or set Type-C/USB role (0x0E/0x0F)\n"
		"  port <auto|a|outer|b|inner>               Select active Type-C port (auto/outer-A/inner-B)\n"
		"  mux <modem|phone>                         Switch Type-C A USB D+/D- PA4 mux\n"
		"  vbus <on|off> [auto|a|outer|b|inner]      Control OTG 5V VBUS (A:PB8/Q3, B:PB10/Q7)\n"
		"  backup <out.bin>                          Dump MCU flash via LDROM IAP (if supported)\n"
		"  verify <fw.hex> [--allow-high]            Read back & verify APROM against Intel HEX\n"
		"  flash <fw.hex> [--dry-run] [--allow-high] [--write-config] [--verify]\n"
		"                                            Validate & flash Intel HEX via LDROM IAP\n");
}

int main(int argc, char **argv)
{
	const char *cmd;

	if (argc < 2) {
		usage();
		return 1;
	}
	cmd = argv[1];

	if (!strcmp(cmd, "info"))
		return cmd_info();
	if (!strcmp(cmd, "adc") && argc >= 3)
		return cmd_adc(atoi(argv[2]));
	if (!strcmp(cmd, "gpio-get") && argc >= 3)
		return cmd_gpio(0, (uint8_t)atoi(argv[2]), 0);
	if (!strcmp(cmd, "gpio-set") && argc >= 4)
		return cmd_gpio(1, (uint8_t)atoi(argv[2]),
				(uint8_t)(atoi(argv[3]) != 0));
	if (!strcmp(cmd, "role")) {
		const char *sub = (argc >= 3) ? argv[2] : "status";
		uint8_t port = SY108_MCU_PORT_AUTO;

		if (argc >= 4 && parse_port_arg(argv[3], &port) < 0) {
			usage();
			return 1;
		}
		if (!strcmp(sub, "status"))
			return cmd_role_op(SY108_MCU_ROLE_OP_QUERY, 0, port);
		if (!strcmp(sub, "auto") || !strcmp(sub, "drp"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_MODE, 0, port);
		if (!strcmp(sub, "device") || !strcmp(sub, "ufp"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_MODE, 1, port);
		if (!strcmp(sub, "host") || !strcmp(sub, "dfp"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_MODE, 2, port);
		if (!strcmp(sub, "dr_swap"))
			return cmd_role_op(SY108_MCU_ROLE_OP_DR_SWAP, 0, port);
		if (!strcmp(sub, "pr_swap"))
			return cmd_role_op(SY108_MCU_ROLE_OP_PR_SWAP, 0, port);
		usage();
		return 1;
	}
	if (!strcmp(cmd, "port") && argc >= 3) {
		uint8_t port = SY108_MCU_PORT_AUTO;

		if (parse_port_arg(argv[2], &port) < 0) {
			usage();
			return 1;
		}
		return cmd_role_op(SY108_MCU_ROLE_OP_SET_PORT, port, port);
	}
	if (!strcmp(cmd, "mux") && argc >= 3) {
		if (!strcmp(argv[2], "modem"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_MUX, 0,
					   SY108_MCU_PORT_A);
		if (!strcmp(argv[2], "phone"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_MUX, 1,
					   SY108_MCU_PORT_B);
		usage();
		return 1;
	}
	if (!strcmp(cmd, "vbus") && argc >= 3) {
		uint8_t port = SY108_MCU_PORT_AUTO;

		if (argc >= 4 && parse_port_arg(argv[3], &port) < 0) {
			usage();
			return 1;
		}
		if (!strcmp(argv[2], "off"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_VBUS, 0, port);
		if (!strcmp(argv[2], "on"))
			return cmd_role_op(SY108_MCU_ROLE_OP_SET_VBUS, 1, port);
		usage();
		return 1;
	}
	if (!strcmp(cmd, "backup") && argc >= 3)
		return cmd_backup(argv[2]);
	if (!strcmp(cmd, "verify") && argc >= 3) {
		int allow_high = (argc >= 4 && !strcmp(argv[3], "--allow-high"));

		if (argc >= 4 && !allow_high) {
			usage();
			return 1;
		}
		return cmd_verify(argv[2], allow_high);
	}
	if (!strcmp(cmd, "flash") && argc >= 3) {
		int dry = 0, allow_high = 0, write_cfg = 0, do_verify = 0, i;

		for (i = 3; i < argc; i++) {
			if (!strcmp(argv[i], "--dry-run"))
				dry = 1;
			else if (!strcmp(argv[i], "--allow-high"))
				allow_high = 1;
			else if (!strcmp(argv[i], "--write-config"))
				write_cfg = 1;
			else if (!strcmp(argv[i], "--verify"))
				do_verify = 1;
			else {
				usage();
				return 1;
			}
		}
		return cmd_flash(argv[2], dry, allow_high, write_cfg, do_verify);
	}

	usage();
	return 1;
}
