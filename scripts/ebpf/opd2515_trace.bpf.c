/* Strictly READ-ONLY arm64 eBPF kprobe/kretprobe tracer for OPPO Pad Mini (OPD2515).
 * Target kernel: Linux 6.12.x-android16 arm64 (GKI).
 *
 * Captures full raw binary payloads via bpf_probe_read_kernel() into a BPF ringbuf:
 *   - Wi-Fi: WMI TX/RX (qca_cld3_wcn7750), QMI TX/RX (qmi_helpers), SMP2P & Power (icnss2)
 *   - BT:    HCI TX/RX (bluetooth) + QMI
 *   - Power: RPMh (qcom_rpmh), clk_core_set_rate_nolock, regulator_enable
 *   - Custom: generic kprobe/kretprobe register dump
 */
#include "opd2515_trace_abi.h"

#define SEC(NAME) __attribute__((section(NAME), used))
#define __always_inline inline __attribute__((always_inline))

/* Minimal arm64 user_pt_regs */
struct pt_regs {
    u64 regs[31];
    u64 sp;
    u64 pc;
    u64 pstate;
};

/* BPF helper signatures (Linux UAPI) */
static void *(*bpf_map_lookup_elem)(void *map, const void *key) = (void *)1;
static long (*bpf_map_update_elem)(void *map, const void *key, const void *val, u64 flags) = (void *)2;
static long (*bpf_map_delete_elem)(void *map, const void *key) = (void *)3;
static u64 (*bpf_ktime_get_ns)(void) = (void *)5;
static u64 (*bpf_get_current_pid_tgid)(void) = (void *)14;
static long (*bpf_get_current_comm)(void *buf, u32 size_of_buf) = (void *)16;
static long (*bpf_probe_read_kernel)(void *dst, u32 size, const void *unsafe_ptr) = (void *)113;
static void *(*bpf_ringbuf_reserve)(void *ringbuf, u64 size, u64 flags) = (void *)131;
static void (*bpf_ringbuf_submit)(void *data, u64 flags) = (void *)132;

/* Legacy map definitions — relocated by gen_bpf_header.py & patched at load time by opd2515_loader */
struct bpf_map_def {
    u32 type;
    u32 key_size;
    u32 value_size;
    u32 max_entries;
    u32 map_flags;
};

struct inflight_call {
    u64 ts_ns;
    u64 arg0;
    u64 arg1;
    u64 arg2;
    u32 id;
    u32 len;
};

/* Map 0: ringbuf (BPF_MAP_TYPE_RINGBUF = 27) */
struct bpf_map_def SEC("maps") rb = {
    .type = 27,
    .key_size = 0,
    .value_size = 0,
    .max_entries = OPD_RINGBUF_SIZE,
    .map_flags = 0,
};

/* Map 1: inflight hash keyed by (u64)(tid | (tag << 32)) (BPF_MAP_TYPE_HASH = 1) */
struct bpf_map_def SEC("maps") inflight = {
    .type = 1,
    .key_size = sizeof(u64),
    .value_size = sizeof(struct inflight_call),
    .max_entries = 1024,
    .map_flags = 0,
};

static __always_inline void fill_common(struct opd_ev_hdr *h, u16 ev_type, u32 id) {
    u64 pid_tgid = bpf_get_current_pid_tgid();
    h->magic = OPD_TRACE_MAGIC;
    h->ev_type = ev_type;
    h->flags = 0;
    h->ts_ns = bpf_ktime_get_ns();
    h->pid = (u32)(pid_tgid >> 32);
    h->tid = (u32)pid_tgid;
    h->id = id;
    h->orig_len = 0;
    h->cap_len = 0;
    h->ret = 0;
    h->arg0 = 0;
    h->arg1 = 0;
    h->arg2 = 0;
    bpf_get_current_comm(h->comm, sizeof(h->comm));
}

static __always_inline u32 clamp_payload(u32 len, u16 *flags) {
    if (len > OPD_MAX_PAYLOAD) {
        *flags |= OPD_FLAG_TRUNCATED;
        return OPD_MAX_PAYLOAD;
    }
    return len;
}

static __always_inline u32 read_payload_safe(u8 *dst, u32 cap, u64 src_ptr) {
    if (!src_ptr || cap == 0) return 0;
    /* Verifier barrier: guarantee umin>=1, umax<=OPD_MAX_PAYLOAD on the exact register passed to helper */
    __asm__ volatile("" : "+r"(cap));
    cap &= 0xfffu;
    if (cap == 0) return 0;
    if (cap > OPD_MAX_PAYLOAD) cap = OPD_MAX_PAYLOAD;
    if (bpf_probe_read_kernel(dst, cap, (const void *)src_ptr) == 0) {
        return cap;
    }
    return 0;
}

/* =========================================================================
 * 1. Wi-Fi WMI TX: wmi_unified_cmd_send_fl(wmi_handle, skb, len, cmd_id, func, line)
 * ========================================================================= */
SEC("kprobe/wmi_unified_cmd_send_fl")
int kp_wmi_tx(struct pt_regs *ctx) {
    u64 wmi_handle = ctx->regs[0];
    u64 skb_ptr    = ctx->regs[1];
    u32 len        = (u32)ctx->regs[2];
    u32 cmd_id     = (u32)ctx->regs[3];
    u32 line       = (u32)ctx->regs[5];

    /* Save inflight state for kretprobe correlation (tag 1) */
    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)1 << 32) | (u32)pid_tgid;
    struct inflight_call ic = {};
    ic.ts_ns = bpf_ktime_get_ns();
    ic.id    = cmd_id;
    ic.len   = len;
    ic.arg0  = wmi_handle;
    ic.arg1  = line;
    bpf_map_update_elem(&inflight, &key, &ic, 0);

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;

    fill_common(&ev->hdr, OPD_EV_WMI_TX, cmd_id);
    ev->hdr.ts_ns    = ic.ts_ns;
    ev->hdr.orig_len = len;
    ev->hdr.arg0     = wmi_handle;
    ev->hdr.arg1     = line;

    u64 data_ptr = 0;
    if (skb_ptr) {
        bpf_probe_read_kernel(&data_ptr, sizeof(data_ptr), (const void *)(skb_ptr + OPD_SKB_DATA_OFF));
    }
    u32 cap = clamp_payload(len, &ev->hdr.flags);
    ev->hdr.cap_len = read_payload_safe(ev->data, cap, data_ptr);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kretprobe/wmi_unified_cmd_send_fl")
int krp_wmi_tx(struct pt_regs *ctx) {
    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)1 << 32) | (u32)pid_tgid;
    struct inflight_call *ic = bpf_map_lookup_elem(&inflight, &key);

    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) {
        if (ic) bpf_map_delete_elem(&inflight, &key);
        return 0;
    }

    u32 cmd_id = ic ? ic->id : 0;
    fill_common(ev, OPD_EV_WMI_TX_RET, cmd_id);
    ev->flags   |= OPD_FLAG_HAS_RET;
    ev->ret      = (s32)ctx->regs[0];
    ev->orig_len = ic ? ic->len : 0;
    ev->arg0     = ic ? (ev->ts_ns - ic->ts_ns) : 0; /* duration_ns */
    ev->arg1     = ic ? ic->arg1 : 0;                /* line */
    if (ic) bpf_map_delete_elem(&inflight, &key);

    bpf_ringbuf_submit(ev, 0);
    return 0;
}

/* =========================================================================
 * 2. Wi-Fi WMI RX: __wmi_control_rx(wmi_handle, skb)
 *    skb->data starts with 4-byte WMI header: evt_id = (*(u32 *)data) & 0xffffff
 * ========================================================================= */
SEC("kprobe/__wmi_control_rx")
int kp_wmi_rx(struct pt_regs *ctx) {
    u64 wmi_handle = ctx->regs[0];
    u64 skb_ptr    = ctx->regs[1];
    if (!skb_ptr) return 0;

    u64 data_ptr = 0;
    u32 skb_len  = 0;
    bpf_probe_read_kernel(&data_ptr, sizeof(data_ptr), (const void *)(skb_ptr + OPD_SKB_DATA_OFF));
    bpf_probe_read_kernel(&skb_len,  sizeof(skb_len),  (const void *)(skb_ptr + OPD_SKB_LEN_OFF));
    if (!data_ptr || skb_len < 4) return 0;

    u32 wmi_hdr = 0;
    bpf_probe_read_kernel(&wmi_hdr, sizeof(wmi_hdr), (const void *)data_ptr);
    u32 evt_id = wmi_hdr & 0x00ffffffu;
    u32 payload_len = skb_len - 4u;

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;

    fill_common(&ev->hdr, OPD_EV_WMI_RX, evt_id);
    ev->hdr.orig_len = payload_len;
    ev->hdr.arg0     = wmi_handle;
    ev->hdr.arg1     = wmi_hdr;

    u32 cap = clamp_payload(payload_len, &ev->hdr.flags);
    ev->hdr.cap_len = read_payload_safe(ev->data, cap, data_ptr + 4u);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

/* =========================================================================
 * 3. QMI TX: qmi_send_message + kretprobe/qmi_encode_message + kretprobe/qmi_send_message
 *    qmi_send_message(qmi, sq, txn, type, msg_id, len, ei, c_struct)
 *    qmi_encode_message returns wire_buf: [type(1), txn_id(2), msg_id(2), msg_len(2), tlvs...]
 * ========================================================================= */
SEC("kprobe/qmi_send_message")
int kp_qmi_send(struct pt_regs *ctx) {
    u64 qmi_ptr = ctx->regs[0];
    u64 sq_ptr  = ctx->regs[1];
    u32 type    = (u32)ctx->regs[3];
    u32 msg_id  = (u32)ctx->regs[4];
    u32 sq_node = 0, sq_port = 0;

    if (sq_ptr) {
        bpf_probe_read_kernel(&sq_node, sizeof(sq_node), (const void *)(sq_ptr + OPD_SQ_NODE_OFF));
        bpf_probe_read_kernel(&sq_port, sizeof(sq_port), (const void *)(sq_ptr + OPD_SQ_PORT_OFF));
    }

    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)2 << 32) | (u32)pid_tgid;
    struct inflight_call ic = {};
    ic.ts_ns = bpf_ktime_get_ns();
    ic.id    = msg_id;
    ic.len   = type;
    ic.arg0  = ((u64)sq_node << 32) | sq_port;
    ic.arg1  = qmi_ptr;
    bpf_map_update_elem(&inflight, &key, &ic, 0);
    return 0;
}

SEC("kretprobe/qmi_encode_message")
int krp_qmi_encode(struct pt_regs *ctx) {
    u64 wire_ptr = ctx->regs[0];
    /* Skip NULL or ERR_PTR (-4095..-1) */
    if (!wire_ptr || wire_ptr >= 0xfffffffffffff000ULL) return 0;

    u8 hdr7[8] = {};
    if (bpf_probe_read_kernel(hdr7, 7, (const void *)wire_ptr) != 0) return 0;

    u32 ctrl    = hdr7[0];
    u32 txn_id  = (u32)hdr7[1] | ((u32)hdr7[2] << 8);
    u32 msg_id  = (u32)hdr7[3] | ((u32)hdr7[4] << 8);
    u32 msg_len = (u32)hdr7[5] | ((u32)hdr7[6] << 8);
    u32 total   = 7u + msg_len;

    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)2 << 32) | (u32)pid_tgid;
    struct inflight_call *ic = bpf_map_lookup_elem(&inflight, &key);

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;

    fill_common(&ev->hdr, OPD_EV_QMI_TX, msg_id);
    ev->hdr.orig_len = total;
    ev->hdr.arg0     = ((u64)ctrl << 32) | txn_id;
    ev->hdr.arg1     = ic ? ic->arg0 : 0; /* (sq_node << 32) | sq_port */
    ev->hdr.arg2     = ic ? ic->arg1 : 0; /* qmi_handle ptr */

    u32 cap = clamp_payload(total, &ev->hdr.flags);
    ev->hdr.cap_len = read_payload_safe(ev->data, cap, wire_ptr);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kretprobe/qmi_send_message")
int krp_qmi_send(struct pt_regs *ctx) {
    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)2 << 32) | (u32)pid_tgid;
    struct inflight_call *ic = bpf_map_lookup_elem(&inflight, &key);

    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) {
        if (ic) bpf_map_delete_elem(&inflight, &key);
        return 0;
    }

    fill_common(ev, OPD_EV_QMI_TX_RET, ic ? ic->id : 0);
    ev->flags |= OPD_FLAG_HAS_RET;
    ev->ret    = (s32)ctx->regs[0];
    ev->arg0   = ic ? (ev->ts_ns - ic->ts_ns) : 0;
    ev->arg1   = ic ? ic->arg0 : 0; /* (sq_node << 32) | sq_port */
    ev->arg2   = ic ? ic->arg1 : 0; /* qmi_handle ptr */
    if (ic) bpf_map_delete_elem(&inflight, &key);

    bpf_ringbuf_submit(ev, 0);
    return 0;
}

/* =========================================================================
 * 4. QMI RX: qmi_invoke_handler(qmi, sq, txn, data, len) & qmi_decode_message(buf, len, c_struct, ei)
 * ========================================================================= */
SEC("kprobe/qmi_invoke_handler")
int kp_qmi_rx_ind(struct pt_regs *ctx) {
    u64 qmi_ptr  = ctx->regs[0];
    u64 sq_ptr   = ctx->regs[1];
    u64 wire_ptr = ctx->regs[3];
    u32 total    = (u32)ctx->regs[4];
    if (!wire_ptr || total < 7) return 0;

    u8 hdr7[8] = {};
    if (bpf_probe_read_kernel(hdr7, 7, (const void *)wire_ptr) != 0) return 0;
    u32 ctrl   = hdr7[0];
    u32 txn_id = (u32)hdr7[1] | ((u32)hdr7[2] << 8);
    u32 msg_id = (u32)hdr7[3] | ((u32)hdr7[4] << 8);

    u32 sq_node = 0, sq_port = 0;
    if (sq_ptr) {
        bpf_probe_read_kernel(&sq_node, sizeof(sq_node), (const void *)(sq_ptr + OPD_SQ_NODE_OFF));
        bpf_probe_read_kernel(&sq_port, sizeof(sq_port), (const void *)(sq_ptr + OPD_SQ_PORT_OFF));
    }

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;

    fill_common(&ev->hdr, OPD_EV_QMI_RX_IND, msg_id);
    ev->hdr.orig_len = total;
    ev->hdr.arg0     = ((u64)ctrl << 32) | txn_id;
    ev->hdr.arg1     = ((u64)sq_node << 32) | sq_port;
    ev->hdr.arg2     = qmi_ptr;

    u32 cap = clamp_payload(total, &ev->hdr.flags);
    ev->hdr.cap_len = read_payload_safe(ev->data, cap, wire_ptr);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kprobe/qmi_decode_message")
int kp_qmi_rx_dec(struct pt_regs *ctx) {
    u64 wire_ptr = ctx->regs[0];
    u32 total    = (u32)ctx->regs[1];
    if (!wire_ptr || total < 7) return 0;

    u8 hdr7[8] = {};
    if (bpf_probe_read_kernel(hdr7, 7, (const void *)wire_ptr) != 0) return 0;
    u32 ctrl   = hdr7[0];
    u32 txn_id = (u32)hdr7[1] | ((u32)hdr7[2] << 8);
    u32 msg_id = (u32)hdr7[3] | ((u32)hdr7[4] << 8);

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;

    fill_common(&ev->hdr, OPD_EV_QMI_RX_DEC, msg_id);
    ev->hdr.orig_len = total;
    ev->hdr.arg0     = ((u64)ctrl << 32) | txn_id;

    u32 cap = clamp_payload(total, &ev->hdr.flags);
    ev->hdr.cap_len = read_payload_safe(ev->data, cap, wire_ptr);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

/* =========================================================================
 * 5. icnss2 SMP2P & Power / Lifecycle triggers
 * ========================================================================= */
SEC("kprobe/icnss_send_smp2p")
int kp_icnss_smp2p(struct pt_regs *ctx) {
    u32 val = (u32)ctx->regs[1];
    u32 idx = (u32)ctx->regs[2];

    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)3 << 32) | (u32)pid_tgid;
    struct inflight_call ic = {};
    ic.ts_ns = bpf_ktime_get_ns();
    ic.id    = idx;
    ic.arg0  = val;
    bpf_map_update_elem(&inflight, &key, &ic, 0);

    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(ev, OPD_EV_ICNSS_SMP2P, idx);
    ev->ts_ns = ic.ts_ns;
    ev->arg0  = val;
    ev->arg1  = idx;
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kretprobe/icnss_send_smp2p")
int krp_icnss_smp2p(struct pt_regs *ctx) {
    u64 pid_tgid = bpf_get_current_pid_tgid();
    u64 key = ((u64)3 << 32) | (u32)pid_tgid;
    struct inflight_call *ic = bpf_map_lookup_elem(&inflight, &key);

    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) {
        if (ic) bpf_map_delete_elem(&inflight, &key);
        return 0;
    }
    fill_common(ev, OPD_EV_ICNSS_SMP2P_R, ic ? ic->id : 0);
    ev->flags |= OPD_FLAG_HAS_RET;
    ev->ret    = (s32)ctx->regs[0];
    ev->arg0   = ic ? ic->arg0 : 0;                  /* val */
    ev->arg1   = ic ? (ev->ts_ns - ic->ts_ns) : 0;   /* dur_ns */
    if (ic) bpf_map_delete_elem(&inflight, &key);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

static __always_inline int emit_icnss_life(struct pt_regs *ctx, u32 op_id) {
    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(ev, OPD_EV_ICNSS_POWER, op_id);
    ev->arg0 = ctx->regs[0];
    ev->arg1 = ctx->regs[1];
    ev->arg2 = ctx->regs[2];
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kprobe/icnss_power_on")          int kp_icnss_pon(struct pt_regs *ctx)     { return emit_icnss_life(ctx, 1); }
SEC("kprobe/icnss_power_off")         int kp_icnss_poff(struct pt_regs *ctx)    { return emit_icnss_life(ctx, 2); }
SEC("kprobe/icnss_hw_power_on")       int kp_icnss_hwpon(struct pt_regs *ctx)   { return emit_icnss_life(ctx, 3); }
SEC("kprobe/icnss_hw_power_off")      int kp_icnss_hwpoff(struct pt_regs *ctx)  { return emit_icnss_life(ctx, 4); }
SEC("kprobe/icnss_driver_event_post") int kp_icnss_drv_ev(struct pt_regs *ctx)  { return emit_icnss_life(ctx, 5); }
SEC("kprobe/wlfw_wlan_mode_send_sync_msg") int kp_icnss_mode(struct pt_regs *ctx) { return emit_icnss_life(ctx, 6); }

/* =========================================================================
 * 6. Bluetooth HCI templates: hci_send_frame(hdev, skb) / hci_recv_frame(hdev, skb)
 * ========================================================================= */
static __always_inline int emit_bt_hci(struct pt_regs *ctx, u16 ev_type) {
    u64 hdev    = ctx->regs[0];
    u64 skb_ptr = ctx->regs[1];
    if (!skb_ptr) return 0;

    u64 data_ptr = 0;
    u32 skb_len  = 0;
    u8  pkt_type = 0;
    bpf_probe_read_kernel(&data_ptr, sizeof(data_ptr), (const void *)(skb_ptr + OPD_SKB_DATA_OFF));
    bpf_probe_read_kernel(&skb_len,  sizeof(skb_len),  (const void *)(skb_ptr + OPD_SKB_LEN_OFF));
    bpf_probe_read_kernel(&pkt_type, sizeof(pkt_type), (const void *)(skb_ptr + OPD_SKB_CB_OFF));

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(&ev->hdr, ev_type, pkt_type);
    ev->hdr.orig_len = skb_len;
    ev->hdr.arg0     = hdev;

    u32 cap = clamp_payload(skb_len, &ev->hdr.flags);
    ev->hdr.cap_len = read_payload_safe(ev->data, cap, data_ptr);
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kprobe/hci_send_frame") int kp_bt_hci_tx(struct pt_regs *ctx) { return emit_bt_hci(ctx, OPD_EV_BT_HCI_TX); }
SEC("kprobe/hci_recv_frame") int kp_bt_hci_rx(struct pt_regs *ctx) { return emit_bt_hci(ctx, OPD_EV_BT_HCI_RX); }

/* =========================================================================
 * 7. Stage 7 Power templates: rpmh_write / rpmh_write_async / clk / regulator
 * ========================================================================= */
static __always_inline int emit_rpmh(struct pt_regs *ctx, u32 is_async) {
    /* rpmh_write(dev, state, const struct tcs_cmd *cmd, u32 n)
     * struct tcs_cmd { u32 addr; u32 data; u32 wait; } (12 bytes each) */
    u32 state   = (u32)ctx->regs[1];
    u64 cmd_ptr = ctx->regs[2];
    u32 n       = (u32)ctx->regs[3];
    u32 bytes   = n * 12u;

    struct opd_ev_large *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(&ev->hdr, OPD_EV_POWER_RPMH, state);
    ev->hdr.orig_len = bytes;
    ev->hdr.arg0     = is_async;
    ev->hdr.arg1     = n;
    ev->hdr.arg2     = ctx->regs[0]; /* dev ptr */

    u32 cap = bytes > 192u ? 192u : bytes; /* up to 16 tcs_cmd entries */
    if (bytes > 192u) ev->hdr.flags |= OPD_FLAG_TRUNCATED;
    if (cmd_ptr && cap > 0) {
        if (bpf_probe_read_kernel(ev->data, cap, (const void *)cmd_ptr) == 0) {
            ev->hdr.cap_len = cap;
        }
    }
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kprobe/rpmh_write")       int kp_rpmh_write(struct pt_regs *ctx)       { return emit_rpmh(ctx, 0); }
SEC("kprobe/rpmh_write_async") int kp_rpmh_write_async(struct pt_regs *ctx) { return emit_rpmh(ctx, 1); }

SEC("kprobe/clk_core_set_rate_nolock")
int kp_clk_set_rate(struct pt_regs *ctx) {
    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(ev, OPD_EV_POWER_CLK, 0);
    ev->arg0 = ctx->regs[0]; /* struct clk_core * */
    ev->arg1 = ctx->regs[1]; /* unsigned long req_rate */
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kprobe/regulator_enable")
int kp_reg_enable(struct pt_regs *ctx) {
    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(ev, OPD_EV_POWER_REG, 0);
    ev->arg0 = ctx->regs[0]; /* struct regulator * */
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

/* =========================================================================
 * 8. Generic custom kprobe/kretprobe (attached to any user-specified symbol)
 * ========================================================================= */
SEC("kprobe/custom_enter")
int kp_custom_enter(struct pt_regs *ctx) {
    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(ev, OPD_EV_CUSTOM_ENTER, (u32)ctx->pc);
    ev->arg0 = ctx->regs[0];
    ev->arg1 = ctx->regs[1];
    ev->arg2 = ctx->regs[2];
    ev->orig_len = (u32)ctx->regs[3];
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

SEC("kretprobe/custom_exit")
int krp_custom_exit(struct pt_regs *ctx) {
    struct opd_ev_hdr *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
    if (!ev) return 0;
    fill_common(ev, OPD_EV_CUSTOM_EXIT, 0);
    ev->flags |= OPD_FLAG_HAS_RET;
    ev->ret  = (s32)ctx->regs[0];
    ev->arg0 = ctx->regs[0];
    bpf_ringbuf_submit(ev, 0);
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
