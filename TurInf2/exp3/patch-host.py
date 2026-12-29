#!/usr/bin/env python3
import pathlib
import sys


def replace_once(text: str, old: str, new: str) -> str:
    count = text.count(old)
    if count != 1:
        raise RuntimeError(f"expected one anchor, found {count}: {old[:100]!r}")
    return text.replace(old, new, 1)


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("usage: patch-host.py INPUT OUTPUT")
    source = pathlib.Path(sys.argv[1])
    dest = pathlib.Path(sys.argv[2])
    text = source.read_text()

    text = replace_once(text, '#include "htp-drv.h"\n', '#include "htp-drv.h"\n#include "exp3-host-trace.h"\n')
    text = replace_once(
        text,
        "err = htp_iface_start(this->handle, this->session_id, this->queue_id, this->n_threads, opt_nhmx, this->max_vmem, (uint32_t) opt_power_mode);",
        "err = htp_iface_start(this->handle, this->session_id, this->queue_id, this->n_threads, opt_nhmx, this->max_vmem, (uint32_t) opt_power_mode, exp3_host_trace_mode());",
    )
    text = replace_once(
        text,
        "    this->valid_iface = true;\n",
        "    this->valid_iface = true;\n    exp3_host_session_start(this->handle);\n",
    )
    text = replace_once(
        text,
        "        // Stop dspqueue/opbatch processing\n",
        "        this->flush_sync();\n        exp3_host_export(this->handle);\n\n        // Stop dspqueue/opbatch processing\n",
    )
    text = replace_once(
        text,
        "static ggml_status ggml_backend_hexagon_graph_compute(ggml_backend_t backend, ggml_cgraph * graph) {\n",
        "static ggml_status ggml_backend_hexagon_graph_compute(ggml_backend_t backend, ggml_cgraph * graph) {\n    exp3_host_scope exp3_graph_scope(EXP3_EVT_CPU_GRAPH_BEGIN, EXP3_EVT_CPU_GRAPH_END);\n",
    )
    text = replace_once(
        text,
        "static void ggml_backend_hexagon_synchronize(ggml_backend_t backend) {\n",
        "static void ggml_backend_hexagon_synchronize(ggml_backend_t backend) {\n    exp3_host_scope exp3_sync_scope(EXP3_EVT_CPU_SYNC_BEGIN, EXP3_EVT_CPU_SYNC_END);\n",
    )
    text = replace_once(
        text,
        "        int err = dspqueue_read(this->queue, &flags, 1, &n_dbufs, &dbuf, sizeof(rsp), &rsp_size, (uint8_t *) &rsp, timeo);",
        "        exp3_host_scope exp3_rpc_read_scope(EXP3_EVT_CPU_RPC_READ_BEGIN, EXP3_EVT_CPU_RPC_READ_END, this->batch_rsp_seq + 1);\n        int err = dspqueue_read(this->queue, &flags, 1, &n_dbufs, &dbuf, sizeof(rsp), &rsp_size, (uint8_t *) &rsp, timeo);",
    )
    text = replace_once(
        text,
        "        int err = dspqueue_write(sub->queue, 0, 1, &sub_dbuf, sizeof(sub_req), (const uint8_t*) &sub_req, DSPQUEUE_TIMEOUT);",
        "        exp3_host_scope exp3_rpc_write_scope(EXP3_EVT_CPU_RPC_WRITE_BEGIN, EXP3_EVT_CPU_RPC_WRITE_END, seq);\n        int err = dspqueue_write(sub->queue, 0, 1, &sub_dbuf, sizeof(sub_req), (const uint8_t*) &sub_req, DSPQUEUE_TIMEOUT);",
    )
    text = replace_once(
        text,
        "    int err = dspqueue_write(this->queue, 0, 1, &dbuf, sizeof(req), (const uint8_t*) &req, DSPQUEUE_TIMEOUT);",
        "    exp3_host_scope exp3_rpc_write_scope(EXP3_EVT_CPU_RPC_WRITE_BEGIN, EXP3_EVT_CPU_RPC_WRITE_END, seq);\n    int err = dspqueue_write(this->queue, 0, 1, &dbuf, sizeof(req), (const uint8_t *) &req, DSPQUEUE_TIMEOUT);",
    )

    dest.write_text(text)


if __name__ == "__main__":
    main()
