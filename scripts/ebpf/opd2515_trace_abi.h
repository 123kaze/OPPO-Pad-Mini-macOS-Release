/* Shared ABI between opd2515_trace.bpf.c, opd2515_loader.c, and parse_trace_bin.py.
 * Strictly read-only kernel event capture format (little-endian arm64).
 */
#ifndef OPD2515_TRACE_ABI_H
#define OPD2515_TRACE_ABI_H

#define OPD_TRACE_MAGIC         0x4F504454u /* 'OPDT' */
#define OPD_MAX_PAYLOAD         3584u       /* Covers max WMI msg (3512B) & QMI/HCI packets */
#define OPD_RINGBUF_SIZE        (8u * 1024u * 1024u) /* 8 MiB ringbuf */

/* Verified offsets on OPD2515 Linux 6.12.58-android16-6 (from qca_cld3_wcn7750.ko & qmi_helpers.ko) */
#define OPD_SKB_LEN_OFF         0x70u
#define OPD_SKB_DATA_OFF        0xe0u
#define OPD_SKB_CB_OFF          0x28u
#define OPD_SQ_NODE_OFF         0x04u
#define OPD_SQ_PORT_OFF         0x08u

/* Event types */
enum opd_ev_type {
    OPD_EV_WMI_TX        = 1,  /* wmi_unified_cmd_send_fl entry (full TLV payload) */
    OPD_EV_WMI_TX_RET    = 2,  /* wmi_unified_cmd_send_fl return */
    OPD_EV_WMI_RX        = 3,  /* __wmi_control_rx entry (full WMI event payload) */
    OPD_EV_QMI_TX        = 4,  /* qmi_encode_message return (full wire-encoded QMI pkt) */
    OPD_EV_QMI_TX_RET    = 5,  /* qmi_send_message return */
    OPD_EV_QMI_RX_IND    = 6,  /* qmi_invoke_handler entry (indications, incl. 0-byte FW_READY) */
    OPD_EV_QMI_RX_DEC    = 7,  /* qmi_decode_message entry (responses & decoded indications) */
    OPD_EV_ICNSS_SMP2P   = 8,  /* icnss_send_smp2p entry */
    OPD_EV_ICNSS_SMP2P_R = 9,  /* icnss_send_smp2p return */
    OPD_EV_ICNSS_POWER   = 10, /* icnss_power_on/off / icnss_hw_power_on/off / driver_event_post */
    OPD_EV_BT_HCI_TX     = 20, /* hci_send_frame entry */
    OPD_EV_BT_HCI_RX     = 21, /* hci_recv_frame entry */
    OPD_EV_POWER_RPMH    = 30, /* rpmh_write / rpmh_write_async */
    OPD_EV_POWER_CLK     = 31, /* clk_core_set_rate_nolock */
    OPD_EV_POWER_REG     = 32, /* regulator_enable */
    OPD_EV_CUSTOM_ENTER  = 40, /* generic kprobe entry (x0..x5) */
    OPD_EV_CUSTOM_EXIT   = 41, /* generic kretprobe exit (x0) */
};

#define OPD_FLAG_TRUNCATED      (1u << 0)
#define OPD_FLAG_HAS_RET        (1u << 1)

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed int         s32;
typedef signed long long   s64;

/* Fixed 80-byte event header; followed immediately in the stream by cap_len payload bytes */
struct opd_ev_hdr {
    u32 magic;      /* OPD_TRACE_MAGIC */
    u16 ev_type;    /* enum opd_ev_type */
    u16 flags;      /* OPD_FLAG_* */
    u64 ts_ns;      /* CLOCK_MONOTONIC ns from bpf_ktime_get_ns() */
    u32 pid;        /* TGID */
    u32 tid;        /* TID */
    u32 id;         /* cmd_id / evt_id / qmi_msg_id / power_op / custom_idx */
    u32 orig_len;   /* original payload length in bytes */
    u32 cap_len;    /* captured payload bytes following header (0..OPD_MAX_PAYLOAD) */
    s32 ret;        /* return code or sub-code */
    u64 arg0;       /* extra metadata 0 */
    u64 arg1;       /* extra metadata 1 */
    u64 arg2;       /* extra metadata 2 */
    char comm[16];  /* current->comm */
};

struct opd_ev_large {
    struct opd_ev_hdr hdr;
    u8 data[OPD_MAX_PAYLOAD];
};

#endif /* OPD2515_TRACE_ABI_H */
