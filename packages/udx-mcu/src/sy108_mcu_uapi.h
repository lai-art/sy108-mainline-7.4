/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _SY108_MCU_UAPI_H
#define _SY108_MCU_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define SY108_MCU_DEV_PATH "/dev/sy108_mcu"

/* Runtime 0xAA 0x60 command minor IDs (stock + DRP extension) */
#define SY108_MCU_CMD_ADC_GET        0x01
#define SY108_MCU_CMD_GPIO_SET       0x02
#define SY108_MCU_CMD_GPIO_GET       0x03
#define SY108_MCU_CMD_POWEROFF_REQ   0x04
#define SY108_MCU_CMD_SLEEP_SET      0x05
#define SY108_MCU_CMD_VERSION_GET    0x06
#define SY108_MCU_CMD_SHUTDOWN_SET   0x07
#define SY108_MCU_CMD_NEARBY_GET     0x08
#define SY108_MCU_CMD_RESET_USB_REQ  0x0a
#define SY108_MCU_CMD_ROLE_EVENT     0x0e /* Extended: MCU <-> AP USB/Type-C role */
#define SY108_MCU_CMD_ROLE_CTRL      0x0f /* Extended: AP -> MCU role/mux/PD swap */

/* SY108_MCU_CMD_ROLE_CTRL sub-ops (payload[0], optional payload[2]=port) */
#define SY108_MCU_ROLE_OP_QUERY      0
#define SY108_MCU_ROLE_OP_SET_MODE   1 /* arg: 0=drp/auto, 1=device/rd, 2=host/rp */
#define SY108_MCU_ROLE_OP_DR_SWAP    2 /* arg: 0 */
#define SY108_MCU_ROLE_OP_PR_SWAP    3 /* arg: 0 */
#define SY108_MCU_ROLE_OP_SET_MUX    4 /* arg: 0=modem(PA4=0), 1=phone(PA4=1) */
#define SY108_MCU_ROLE_OP_SET_VBUS   5 /* arg: 0=off, 1=on (port A PB8 / port B Q7) */
#define SY108_MCU_ROLE_OP_SET_PORT   6 /* arg: 0=auto, 1=A(outer), 2=B(inner) */
#define SY108_MCU_ROLE_OP_SET_PORT_TYPE 7 /* arg: 0=DRP, 1=SNK, 2=SRC */
#define SY108_MCU_ROLE_OP_SET_TRY_ROLE  8 /* arg: 0=Try.SNK, 1=Try.SRC, 2=none */
#define SY108_MCU_ROLE_OP_PREFER_SINK   9 /* arg: 0=auto, 1=A, 2=B (dual-sink) */

/* Target / active Type-C port selectors */
#define SY108_MCU_PORT_AUTO          0
#define SY108_MCU_PORT_NONE          0
#define SY108_MCU_PORT_A             1 /* Outer receptacle (TypeC A) */
#define SY108_MCU_PORT_B             2 /* Inner phone plug (TypeC B) */

/* USB roles reported in payload[0] of 0x0E/0xE0 and 0xF0[1] */
#define SY108_MCU_USB_ROLE_NONE      0
#define SY108_MCU_USB_ROLE_DEVICE    1
#define SY108_MCU_USB_ROLE_HOST      2

/* Packed 0x0E/0xE0 bitfields: pay[1]=port_summary, pay[2]=vbus_state, pay[3]=cc_pd */
#define SY108_MCU_ACTIVE_PORT(p1)    ((p1) & 0x03U)
#define SY108_MCU_A_ATTACHED(p1)     (((p1) >> 2) & 0x01U)
#define SY108_MCU_B_ATTACHED(p1)     (((p1) >> 3) & 0x01U)
#define SY108_MCU_TARGET_PORT(p1)    (((p1) >> 4) & 0x03U)
#define SY108_MCU_B_DRP_EN(p1)       (((p1) >> 6) & 0x01U)
#define SY108_MCU_PA4_MUX(p1)        (((p1) >> 7) & 0x01U)

#define SY108_MCU_VBUS_A(p2)         ((p2) & 0x01U)
#define SY108_MCU_VBUS_B(p2)         (((p2) >> 1) & 0x01U)
#define SY108_MCU_B_ROLE(p2)         (((p2) >> 2) & 0x03U)
#define SY108_MCU_A_DEV_TYPE(p2)     (((p2) >> 4) & 0x0fU)

#define SY108_MCU_A_CC_TYPE(p3)      ((p3) & 0x0fU)
#define SY108_MCU_FORCED_ROLE(p3)    (((p3) >> 4) & 0x03U)
#define SY108_MCU_A_IS_PD(p3)        (((p3) >> 6) & 0x01U)
#define SY108_MCU_PHONE_ID(p3)       (((p3) >> 7) & 0x01U)

/* IAP LDROM command IDs (0xAA 0x40 0x00 <cmd> ...) */
#define SY108_MCU_IAP_START          0x01
#define SY108_MCU_IAP_DATA           0x02
#define SY108_MCU_IAP_FINISH         0x03
#define SY108_MCU_IAP_GET_START      0x04
#define SY108_MCU_IAP_GET_DATA       0x05
#define SY108_MCU_IAP_GET_FINISH     0x06

/* LDROM ACK status codes (ack[4]) */
#define SY108_MCU_IAP_STA_OK         0x00
#define SY108_MCU_IAP_STA_CHECK_ERR  0x01
#define SY108_MCU_IAP_STA_CMD_ERR    0x02
#define SY108_MCU_IAP_STA_MODE_ERR   0x03
#define SY108_MCU_IAP_STA_WRITE_ERR  0x04

struct sy108_mcu_cmd_xfer {
	__u8 minor;
	__u8 expected_rsp;
	__u8 tx_len;
	__u8 expected_rx_len;
	__u8 tx_data[64];
	__u8 rx_data[64];
	__u32 timeout_ms;
};

struct sy108_mcu_iap_xfer {
	__u8 tx_data[64];
	__u8 rx_data[64];
	__u8 tx_len;
	__u8 expected_rx_len;
	__u8 actual_rx_len;
	__u8 reserved;
	__u32 timeout_ms;
};

struct sy108_mcu_info {
	__u8 usb_role;
	__u8 typec_state;
	__u8 vbus_out;
	__u8 pd_contract;
	__u8 in_iap;
	__u8 reserved[3];
	__u64 valid_frames;
	__u64 bad_frames;
	__u64 timeouts;
	__u64 usb_reset_events;
	__u64 role_events;
	char firmware_version[65];
};

#define SY108_MCU_IOC_MAGIC 'M'
#define SY108_MCU_IOC_CMD       _IOWR(SY108_MCU_IOC_MAGIC, 1, struct sy108_mcu_cmd_xfer)
#define SY108_MCU_IOC_IAP_ENTER _IO(SY108_MCU_IOC_MAGIC, 2)
#define SY108_MCU_IOC_IAP_XFER  _IOWR(SY108_MCU_IOC_MAGIC, 3, struct sy108_mcu_iap_xfer)
#define SY108_MCU_IOC_IAP_EXIT  _IO(SY108_MCU_IOC_MAGIC, 4)
#define SY108_MCU_IOC_GET_INFO  _IOR(SY108_MCU_IOC_MAGIC, 5, struct sy108_mcu_info)

#endif /* _SY108_MCU_UAPI_H */
