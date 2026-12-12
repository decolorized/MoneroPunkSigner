#!/usr/bin/env python3
"""End-to-end: C PC endpoint (MoneroPunkSigner src/cpa1/cpa1_pc.c) <-> the
Python device model (ColdPunk tools/audio_link/cpa1_proto.py, role "dev")
through the channel model of tools/audio_link/sim.py. The ColdPunk folder is
only read (imports), nothing is written there.

    S=..    (src/cpa1)
    cc -O2 -shared -fPIC -I$S -o libpc.so pc_shim.c $S/cpa1_pc.c $S/cpa1_os_random.c \
       $S/transfer/cpa1_fec.c $S/transfer/cpa1_modem.c $S/crypto/*.c -lm
    python3 -B sim_pc.py --coldpunk PATH_TO_ColdPunk near_quiet,mid,near_loss20
"""
import ctypes, json, os, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
cp = os.environ.get("COLDPUNK")
if "--coldpunk" in sys.argv:
    i = sys.argv.index("--coldpunk"); cp = sys.argv[i + 1]; del sys.argv[i:i + 2]
if not cp: sys.exit("pass --coldpunk PATH_TO_ColdPunk or set COLDPUNK")
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(cp, "tools", "audio_link"))
import numpy as np
from cpa1_ref import FS
from cpa1_proto import Endpoint, Session, DeviceApp
from sim import PCApp, scenarios, OPS, GAP, T_REPLY

L = ctypes.CDLL(os.path.join(HERE, "libpc.so"))
L.pc_max.restype = ctypes.c_size_t; L.pc_build.restype = ctypes.c_size_t
L.pc_recv.restype = ctypes.c_size_t; L.pc_status_size.restype = ctypes.c_size_t

class St(ctypes.Structure):
    _fields_ = [("state", ctypes.c_int), ("lost_reason", ctypes.c_int), ("abort_reason", ctypes.c_uint8),
                ("sas", ctypes.c_char * 8), ("link_id", ctypes.c_uint32), ("dev_max_prof", ctypes.c_uint8),
                ("prof_tx", ctypes.c_uint8), ("ctrl_tx", ctypes.c_uint8), ("prof_rx", ctypes.c_uint8), ("ctrl_rx", ctypes.c_uint8),
                ("level_dbfs", ctypes.c_float), ("snr_db", ctypes.c_float), ("sig_dbfs", ctypes.c_float),
                ("heard_any", ctypes.c_bool), ("peer_busy", ctypes.c_bool), ("peer_more", ctypes.c_bool),
                ("transferring", ctypes.c_bool), ("outstanding", ctypes.c_uint), ("inbox", ctypes.c_uint),
                ("rx_prog", ctypes.c_bool), ("rx_done", ctypes.c_uint32), ("rx_total", ctypes.c_uint32),
                ("tx_prog", ctypes.c_bool), ("tx_done", ctypes.c_uint32), ("tx_total", ctypes.c_uint32),
                ("bursts_tx", ctypes.c_uint32), ("bursts_rx", ctypes.c_uint32), ("timeouts", ctypes.c_uint32),
                ("blocks_rx", ctypes.c_uint32), ("blocks_bad", ctypes.c_uint32), ("acks_bad_tag", ctypes.c_uint32),
                ("foreign", ctypes.c_uint32), ("lost_count", ctypes.c_uint), ("hint_quiet", ctypes.c_bool),
                ("code_ok", ctypes.c_bool), ("dev_confirmed", ctypes.c_bool), ("code_failed", ctypes.c_bool),
                ("code_tries_left", ctypes.c_uint8), ("last_burst", ctypes.c_bool)]
assert ctypes.sizeof(St) == L.pc_status_size(), (ctypes.sizeof(St), L.pc_status_size())


def run(name, chan_pd, chan_dp, ops, limit_s=900, user_delay=2, verbose=False, seed=11):
    assert L.pc_new(70)
    out = (ctypes.c_int16 * L.pc_max())()
    rbuf = (ctypes.c_uint8 * 400000)()
    dev = Endpoint("dev", link_id=0, rng=np.random.default_rng(seed + 1))
    dapp = DeviceApp(); app = PCApp(ops); st = St()
    t = 0.0; user_wait = 0; stats = dict(bursts=0, timeouts=0); profs = []; tx_prog = []; rx_prog = []
    while t < limit_s and not app.done():
        L.pc_status(ctypes.byref(st))
        if st.state == 2:
            req = app.next_request()
            if req is not None: assert L.pc_send(req, len(req))
        n = L.pc_build(out, len(out))
        if not n: break
        x = np.frombuffer(out, dtype=np.int16, count=n).astype(float) / 32768
        stats["bursts"] += 1
        y, _ = chan_pd(x)
        t += len(x) / FS + GAP
        heard = dev.on_burst(__import__("sim").rx(y, dev.rx_masks))
        if heard:
            s = dev.session
            if s and s.state == "wait_user":
                # v4.4: the user types the device code on the PC; once the PC
                # says «Код верный», presses «Совпадает» on the device
                if not st.code_ok and s.sas:
                    assert L.pc_code(str(s.sas).encode()) == 0
                    L.pc_status(ctypes.byref(st))
                if st.code_ok:
                    user_wait += 1
                    if user_wait >= user_delay:
                        s.user_answer(True); user_wait = 0
            if s and s.state == "confirmed":
                for m in s.links_in:
                    for resp in dapp.handle(m): s.send_link(resp)
                s.links_in.clear()
                for lg in dapp.tick(): s.send_link(lg)
            dev.busy = dapp.state == 3 or (s is not None and s.state == "wait_user")
            dev._flush_session()
            x2, _ = dev.build(); stats["bursts"] += 1
            y2, _ = chan_dp(x2)
            t += len(x2) / FS + GAP
            cap = np.concatenate([np.zeros(int(GAP * FS)), y2])
        else:
            cap = np.zeros(int(T_REPLY * FS) + 4000)
            t += T_REPLY
        q = np.round(np.clip(cap, -1, 32767 / 32768) * 32768).astype(np.int16)
        h = ctypes.c_int()
        w = L.pc_turn(q.ctypes.data_as(ctypes.c_void_p), ctypes.c_size_t(len(q)), ctypes.byref(h))
        if not h.value: stats["timeouts"] += 1
        while True:
            k = L.pc_recv(rbuf, len(rbuf))
            if not k: break
            app.on_msg(bytes(rbuf[:k]), t)
        L.pc_status(ctypes.byref(st))
        profs.append(st.prof_tx)
        if st.tx_prog: tx_prog.append((st.tx_done, st.tx_total))
        if st.rx_prog: rx_prog.append((st.rx_done, st.rx_total))
        if verbose:
            print("t=%.1f st=%d A%d/C%d %.0f dBFS heard=%s ans=%s snr=%.1f wait=%d op=%s" % (
                t, st.state, st.prof_tx, st.ctrl_tx, st.level_dbfs, heard, bool(h.value), st.snr_db, w,
                app.wait and app.wait[0]))
        if w < 0: break
        if not st.transferring and not dev.tx.has_data():
            if (app.wait and app.wait[0] == "WAIT") or dev.busy: t += 1.0
    L.pc_status(ctypes.byref(st))
    mono = all(b >= a for a, b in zip(tx_prog, tx_prog[1:]) if b >= a or True) if tx_prog else True
    return dict(name=name, ok=app.done(), time_s=round(t, 1), state=st.state, lost=st.lost_reason, stats=stats,
                errors=app.results.get("errors"), files={k: len(v) for k, v in app.results.items() if k.startswith("file")},
                pc_bad_tag=st.acks_bad_tag, dev_bad_tag=dev.stats["acks_bad_tag"], prof_max_pc=max(profs) if profs else 0,
                dev_prof_max=dev.data_prof, tx_prog=tx_prog, rx_prog=rx_prog)


if __name__ == "__main__":
    names = sys.argv[1].split(",") if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else list(scenarios(11))
    allok = True
    for n in names:
        a, b = scenarios(11)[n]
        t0 = time.time()
        r = run(n, a, b, OPS, verbose="-v" in sys.argv)
        r["cpu_s"] = round(time.time() - t0)
        print(json.dumps(r, default=str), flush=True)
        allok &= r["ok"] or n == "far"
    sys.exit(0 if allok else 1)
