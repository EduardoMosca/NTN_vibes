"""Testes unitários dos gatilhos NTN 3GPP TS 38.331 e extrator de métricas (Marco 9)."""

from __future__ import annotations

import asyncio
import datetime as dt
import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RAN_DIR = ROOT / "ran"
if str(RAN_DIR) not in sys.path:
    sys.path.insert(0, str(RAN_DIR))

import constellation_gen as cg  # type: ignore
import m9_metrics as mm  # type: ignore
import ntn_ho_controller as hc  # type: ignore


class TestTelemetryCacheZmq(unittest.TestCase):
    def test_multipart_zmq_ipc_ingestion_and_healthcheck(self) -> None:
        async def _run() -> None:
            import zmq

            with tempfile.TemporaryDirectory() as td:
                ep = f"ipc://{td}/orbital_telemetry.ipc"
                ctx = zmq.Context()
                pub = ctx.socket(zmq.PUB)
                pub.setsockopt(zmq.LINGER, 0)
                pub.bind(ep)

                cache = hc.TelemetryCache(ep, interval_ms=100.0)
                await cache.start()
                try:
                    await asyncio.sleep(0.15)
                    sat1_pos = list(hc.lla_to_ecef_tuple(-20.0, -47.8, 600000.0))
                    sat2_pos = list(hc.lla_to_ecef_tuple(-21.1, -47.8, 600000.0))
                    ue1_pos = hc.lla_to_ecef_tuple(-21.1775, -47.8103, 546.0)
                    ue2_pos = hc.lla_to_ecef_tuple(-21.1400, -47.7800, 546.0)
                    payload = {
                        "schema_version": "1.0",
                        "seq": 170,
                        "sats": [
                            {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 55.0, "range_km": 710.0, "pos_ecef": sat1_pos},
                            {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 65.0, "range_km": 640.0, "pos_ecef": sat2_pos},
                        ],
                        "ues": [
                            {
                                "ue_idx": 1,
                                "sats": [
                                    {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 55.0, "range_km": 710.0},
                                    {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 65.0, "range_km": 640.0},
                                ],
                            },
                            {
                                "ue_idx": 2,
                                "sats": [
                                    {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 54.4, "range_km": 715.0},
                                    {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 65.6, "range_km": 635.0},
                                ],
                            },
                        ],
                    }
                    # Publica várias vezes em sequência rápida (testa dreno sem CONFLATE).
                    for seq in (170, 171, 172):
                        payload["seq"] = seq
                        pub.send_multipart([b"ntn.telemetry.v1", json.dumps(payload).encode("utf-8")])
                        await asyncio.sleep(0.02)

                    doc = await cache.wait_ready({1, 2}, ue_ids=[1, 2], timeout_s=2.0)
                    self.assertEqual(doc["seq"], 172)

                    s1 = cache.snapshot_for(1, 1, 2, ue1_pos, snr_zenith_db=14.5)
                    s2 = cache.snapshot_for(2, 1, 2, ue2_pos, snr_zenith_db=14.5)
                    assert s1 is not None and s2 is not None
                    self.assertAlmostEqual(s1["t_orb_s"], 17.2, places=2)
                    self.assertAlmostEqual(s1["serving_elev_deg"], 55.0, places=2)
                    self.assertAlmostEqual(s2["serving_elev_deg"], 54.4, places=2)
                    self.assertGreater(s1["serving_snr_db"], 8.0)
                    self.assertGreater(s1["serving_dist_ref_m"], 10000.0)
                    self.assertNotAlmostEqual(s1["serving_dist_ref_m"], s2["serving_dist_ref_m"], places=0)
                finally:
                    await cache.close()
                    pub.close()
                    ctx.term()

        asyncio.run(_run())

    def test_wait_ready_fails_fast_without_telemetry(self) -> None:
        async def _run() -> None:
            with tempfile.TemporaryDirectory() as td:
                cache = hc.TelemetryCache(f"ipc://{td}/missing.ipc")
                await cache.start()
                try:
                    with self.assertRaises(RuntimeError):
                        await cache.wait_ready({1, 2}, timeout_s=0.3)
                finally:
                    await cache.close()

        asyncio.run(_run())


class TestEventA3Evaluator(unittest.TestCase):
    def test_entry_hysteresis_deadzone_and_ttt(self) -> None:
        ev = hc.EventA3Evaluator(offset_db=0.78, hysteresis_db=0.12, ttt_ms=320.0)
        # Entrada exige diff > 0.90 dB; saída em diff < 0.66 dB.
        self.assertFalse(ev.evaluate(10.0, 10.85, t_s=0.0))
        self.assertFalse(ev.evaluate(10.0, 10.85, t_s=1.0))

        self.assertFalse(ev.evaluate(10.0, 10.95, t_s=2.0))
        self.assertFalse(ev.evaluate(10.0, 10.95, t_s=2.2))
        self.assertTrue(ev.evaluate(10.0, 10.95, t_s=2.35))

        # Zona morta (0.66..0.90 dB): mantém estado disparado.
        self.assertTrue(ev.evaluate(10.0, 10.75, t_s=2.5))

        # Saída (< 0.66 dB): reseta.
        self.assertFalse(ev.evaluate(10.0, 10.60, t_s=2.6))


class TestEventT1Evaluator(unittest.TestCase):
    def test_window(self) -> None:
        ev = hc.EventT1Evaluator(t1_threshold_s=23.8)
        self.assertEqual(ev.duration_s, 45.0)
        self.assertFalse(ev.evaluate(23.7))
        self.assertTrue(ev.evaluate(23.8))
        self.assertTrue(ev.evaluate(45.0))
        self.assertTrue(ev.evaluate(68.8))
        self.assertFalse(ev.evaluate(68.9))

    def test_derive_t1_schedule_walker_and_tle(self) -> None:
        ue_lat, ue_lon, ue_alt = -21.1775, -47.8103, 546.0
        with tempfile.TemporaryDirectory() as td:
            old_argv = sys.argv
            try:
                sys.argv = ["constellation_gen.py", "--mode", "walker", "--num-sats", "5", "--out-dir", td, "--window-s", "90"]
                cg.main()
            finally:
                sys.argv = old_argv
            topo_w = json.loads((Path(td) / "topology.json").read_text(encoding="utf-8"))
            sched_w = hc.derive_t1_schedule_from_topology(topo_w, [(1, 2), (2, 3)], min_dwell_s=4.0, elev_threshold_deg=54.0)
            self.assertEqual(sched_w[(1, 2)].duration_s, 45.0)
            self.assertEqual(sched_w[(2, 3)].duration_s, 45.0)
            self.assertGreater(sched_w[(1, 2)].t1_threshold_s, 17.0)
            self.assertLess(sched_w[(1, 2)].t1_threshold_s, 30.0)
            self.assertGreater(sched_w[(2, 3)].t1_threshold_s, sched_w[(1, 2)].t1_threshold_s + 10.0)

        tle_path = ROOT / "configs" / "tle" / "sample_leo_5sat.tle"
        lines = [ln.strip() for ln in tle_path.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.strip().startswith("#")]
        topo_tle = {
            "epoch_utc": "2026-12-29T12:00:00.000Z",
            "window_s": 90.0,
            "ue_position_lla": {"latitude_deg": ue_lat, "longitude_deg": ue_lon, "altitude_m": ue_alt},
            "satellites": [
                {"pci": 1, "orbit": {"type": "tle_sgp4", "line1": lines[1], "line2": lines[2]}},
                {"pci": 2, "orbit": {"type": "tle_sgp4", "line1": lines[4], "line2": lines[5]}},
            ],
        }
        sched_t = hc.derive_t1_schedule_from_topology(topo_tle, [(1, 2)], min_dwell_s=4.0, elev_threshold_deg=54.0)
        self.assertIn((1, 2), sched_t)
        self.assertGreaterEqual(sched_t[(1, 2)].t1_threshold_s, 4.0)
        self.assertLessEqual(sched_t[(1, 2)].t1_threshold_s, 90.0)


class TestEventD1AndSafeSib19(unittest.TestCase):
    def test_nadir_ecef_and_distinct_ue_distances(self) -> None:
        sat_ecef = hc.lla_to_ecef_tuple(-21.1775, -47.8103, 600000.0)
        nadir = hc.sat_nadir_ecef_m(sat_ecef)
        lat_n, lon_n, alt_n = hc.ecef_to_lla_tuple(nadir)
        self.assertAlmostEqual(lat_n, -21.1775, places=3)
        self.assertAlmostEqual(lon_n, -47.8103, places=3)
        self.assertAlmostEqual(alt_n, 0.0, places=0)

        ue1 = hc.lla_to_ecef_tuple(-21.1775, -47.8103, 546.0)
        ue2 = hc.lla_to_ecef_tuple(-21.1400, -47.7800, 546.0)
        self.assertNotAlmostEqual(hc.distance_3d_m(ue1, nadir), hc.distance_3d_m(ue2, nadir), places=1)

    def test_dual_condition_calibrated_thresholds(self) -> None:
        ev = hc.EventD1Evaluator()
        self.assertEqual(ev.thresh1_m, 420000.0)
        self.assertEqual(ev.thresh2_m, 600000.0)
        self.assertEqual(ev.hysteresis_m, 5000.0)
        # Apenas condição 1 satisfeita (ml2 >= 595 km): não dispara.
        self.assertFalse(ev.evaluate(430000.0, 598000.0, t_s=0.0))
        self.assertFalse(ev.evaluate(430000.0, 598000.0, t_s=1.0))
        # Ambas satisfeitas (> 425 km e < 595 km): inicia TTT.
        self.assertFalse(ev.evaluate(430000.0, 350000.0, t_s=2.0))
        self.assertTrue(ev.evaluate(430000.0, 350000.0, t_s=2.25))
        # Zona morta: preserva estado.
        self.assertTrue(ev.evaluate(422000.0, 597000.0, t_s=2.4))
        # Saída por condição 2 (ml2 - hys > 600 km): reseta.
        self.assertFalse(ev.evaluate(430000.0, 610000.0, t_s=2.5))

    def test_safe_sib19_rejects_short_phase_and_wrap_accurately(self) -> None:
        import io
        from contextlib import redirect_stdout

        async def _run() -> None:
            with tempfile.TemporaryDirectory() as td:
                gnb_log = Path(td) / "gnb_m9_sat2.log"
                gnb_log.write_text("", encoding="utf-8")

                async def _writer() -> None:
                    await asyncio.sleep(0.05)
                    with gnb_log.open("a", encoding="utf-8") as f:
                        f.write(
                            "Run periodic config update task cell=0x1 slot=100.0 time=12:00:00\n"
                            "SIB19 msg update, NTN serving cell=0x1: epoch_slot=117.0\n"
                        )
                        f.flush()
                    await asyncio.sleep(0.06)
                    with gnb_log.open("a", encoding="utf-8") as f:
                        f.write(
                            "Run periodic config update task cell=0x1 slot=960.0 time=12:00:01\n"
                            "SIB19 msg update, NTN serving cell=0x1: epoch_slot=6.0\n"
                        )
                        f.flush()
                    await asyncio.sleep(0.06)
                    with gnb_log.open("a", encoding="utf-8") as f:
                        f.write(
                            "Run periodic config update task cell=0x1 slot=164.0 time=12:00:02\n"
                            "SIB19 msg update, NTN serving cell=0x1: epoch_slot=196.0\n"
                        )
                        f.flush()

                buf = io.StringIO()
                with redirect_stdout(buf):
                    w = asyncio.create_task(_writer())
                    pair = await hc.wait_for_safe_target_epoch(gnb_log, min_lead_frames=22, min_safe_frames=22, timeout_s=2.0)
                    await w
                out = buf.getvalue()
                self.assertEqual(pair, (164, 196))
                self.assertIn("+17 frames (< 22)", out)
                self.assertIn("wrap-around SFN", out)
                self.assertNotIn("+70 frames (< 22)", out)

        asyncio.run(_run())

    def test_constellation_gen_si_window_override_and_default_compat(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            old_argv = sys.argv
            try:
                sys.argv = ["constellation_gen.py", "--mode", "walker", "--num-sats", "3", "--out-dir", td]
                cg.main()
            finally:
                sys.argv = old_argv
            txt_default = (Path(td) / "gnb_sat1.yml").read_text(encoding="utf-8")
            self.assertIn("si_window_length: 5", txt_default)
            self.assertIn("si_period: 16", txt_default)

            try:
                sys.argv = [
                    "constellation_gen.py", "--mode", "walker", "--num-sats", "3",
                    "--si-window-length", "320", "--sib2-period", "64", "--out-dir", td,
                ]
                cg.main()
            finally:
                sys.argv = old_argv
            txt_m9 = (Path(td) / "gnb_sat1.yml").read_text(encoding="utf-8")
            self.assertIn("si_window_length: 320", txt_m9)
            self.assertIn("si_period: 64", txt_m9)


class TestM9MetricsExtractor(unittest.TestCase):
    def test_expected_hops_trigger_met_pct_and_avg_elev(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            ipc_dir = base / "ipc"
            log_dir = base / "logs"
            ipc_dir.mkdir()
            log_dir.mkdir()

            (ipc_dir / "gnb_m9_sat1.log").write_text(
                "\n".join(
                    [
                        "2026-12-29T12:00:10.000 [RRC] c-rnti=0x4601: DCCH UL measurementReport",
                        "2026-12-29T12:00:10.100 [XNAP] Tx PDU: HandoverRequest",
                        "2026-12-29T12:00:10.140 [XNAP] Rx PDU: HandoverRequestAcknowledge",
                        "2026-12-29T12:00:10.350 [XNAP] Rx PDU: UEContextRelease",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            (ipc_dir / "gnb_m9_sat2.log").write_text(
                "\n".join(
                    [
                        "2026-12-29T12:00:10.290 [NGAP] Tx PDU ue=0 ran_ue=1 amf_ue=2: PathSwitchRequest",
                        "2026-12-29T12:00:10.310 [NGAP] Rx PDU ue=0 ran_ue=1 amf_ue=2: PathSwitchRequestAcknowledge",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            (ipc_dir / "channel_engine_m9.log").write_text("[STATS] eff_msps=7.68 sample_slip=0\n", encoding="utf-8")
            (log_dir / "m9_a3_ue1_ping.log").write_text(
                "\n".join(
                    [
                        "[1798545610.000] 64 bytes from 10.53.1.2: icmp_seq=1 ttl=60 time=120.0 ms",
                        "[1798545610.100] 64 bytes from 10.53.1.2: icmp_seq=2 ttl=60 time=121.0 ms",
                        "[1798545610.800] 64 bytes from 10.53.1.2: icmp_seq=3 ttl=60 time=119.0 ms",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            events_path = ipc_dir / "ho_events_m9.json"
            # Simula M=3, chain=2 (expected_hops=6) com apenas 3 eventos registrados (1 real, 1 fallback, 1 skip).
            events_path.write_text(
                json.dumps(
                    {
                        "ho_mode": "a3",
                        "num_ues": 3,
                        "chain_len": 2,
                        "expected_hops": 6,
                        "hops": [
                            {
                                "hop": 1, "ue_idx": 1, "serving_pci": 1, "target_pci": 2,
                                "t_trigger": 1798545610.090, "t_ramp_start": 1798545610.160,
                                "trigger_time_s": 10.09, "trigger_condition_met": True,
                                "trigger_condition_reason": "event_a3_3gpp_ts38331",
                                "serving_elev_deg": 52.0, "target_elev_deg": 60.0,
                                "ho_confirmed": True,
                            },
                            {
                                "hop": 1, "ue_idx": 2, "serving_pci": 1, "target_pci": 2,
                                "t_trigger": 1798545612.000, "t_ramp_start": 1798545612.050,
                                "trigger_time_s": 12.0, "trigger_condition_met": False,
                                "trigger_condition_reason": "a3_max_wait_fallback",
                                "serving_elev_deg": 48.0, "target_elev_deg": 56.0,
                                "ho_confirmed": True,
                            },
                            {
                                "hop": 2, "ue_idx": 3, "serving_pci": 2, "target_pci": 3,
                                "t_trigger": 1798545620.000, "t_ramp_start": 1798545620.000,
                                "trigger_time_s": 20.0, "trigger_condition_met": False,
                                "trigger_condition_reason": "skipped_prev_hop_unconfirmed",
                                "status": "skipped_prev_hop_unconfirmed",
                                "ho_confirmed": False,
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            summary = mm.extract_mode_metrics("a3", ipc_dir, log_dir, events_path, ping_count=3)
            self.assertEqual(summary["hops_total"], 6)
            self.assertEqual(summary["hops_confirmed"], 2)
            self.assertAlmostEqual(summary["trigger_met_pct"], 16.67, places=2)
            self.assertAlmostEqual(summary["avg_trigger_elev_deg"], 50.0, places=2)
            self.assertEqual(summary["xnap_prep_ms"], 40.0)
            self.assertEqual(summary["ngap_path_switch_ms"], 20.0)
            self.assertEqual(summary["cp_ho_latency_ms"], 250.0)
            self.assertEqual(summary["hit_ms"], 700.0)
            self.assertEqual(summary["meas_reports_total"], 1)

            agg = mm.aggregate_summaries(log_dir, ["a3"])
            self.assertEqual(agg["modes"][0]["hops_confirmed"], "2/6")
            self.assertAlmostEqual(agg["modes"][0]["trigger_met_pct"], 16.67, places=2)
            self.assertAlmostEqual(agg["modes"][0]["avg_trigger_elev_deg"], 50.0, places=2)


if __name__ == "__main__":
    unittest.main()
