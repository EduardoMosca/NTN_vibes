"""Testes unitários dos gatilhos NTN 3GPP TS 38.331 e extrator de métricas (Marco 9)."""

from __future__ import annotations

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


class TestEventA3Evaluator(unittest.TestCase):
    def test_entry_hysteresis_deadzone_and_ttt(self) -> None:
        ev = hc.EventA3Evaluator(offset_db=0.8, hysteresis_db=0.2, ttt_ms=320.0)
        # Abaixo de offset + hys (1.0 dB): não dispara.
        self.assertFalse(ev.evaluate(10.0, 10.9, t_s=0.0))
        self.assertFalse(ev.evaluate(10.0, 10.9, t_s=1.0))

        # Acima do limiar (1.1 dB > 1.0 dB): inicia TTT mas ainda não dispara em +200 ms.
        self.assertFalse(ev.evaluate(10.0, 11.1, t_s=2.0))
        self.assertFalse(ev.evaluate(10.0, 11.1, t_s=2.2))

        # Sustenta por >= 320 ms: dispara.
        self.assertTrue(ev.evaluate(10.0, 11.1, t_s=2.35))

        # Zona morta (offset - hys <= diff <= offset + hys, i.e., 0.6..1.0 dB): mantém estado disparado.
        self.assertTrue(ev.evaluate(10.0, 10.8, t_s=2.5))

        # Condição de saída (diff < 0.6 dB): reseta.
        self.assertFalse(ev.evaluate(10.0, 10.5, t_s=2.6))


class TestEventT1Evaluator(unittest.TestCase):
    def test_window(self) -> None:
        ev = hc.EventT1Evaluator(t1_threshold_s=10.0, duration_s=5.0)
        self.assertFalse(ev.evaluate(9.9))
        self.assertTrue(ev.evaluate(10.0))
        self.assertTrue(ev.evaluate(12.5))
        self.assertTrue(ev.evaluate(15.0))
        self.assertFalse(ev.evaluate(15.1))

    def test_derive_t1_schedule_walker_and_tle(self) -> None:
        # Constrói topologia Walker sintética mínima com 2 satélites.
        ue_lat, ue_lon, ue_alt = -21.1775, -47.8103, 546.0
        _, r_sat, n_mean, inc_r, raan, u0 = cg.build_circular_leo_pass(
            ue_lat, ue_lon, ue_alt, 600.0, 53.0
        ) if hasattr(cg, "build_circular_leo_pass") else (
            None,
            cg.WGS84_A + 600_000.0,
            (cg.MU_EARTH / ((cg.WGS84_A + 600_000.0) ** 3)) ** 0.5,
            0.925,
            0.0,
            -0.4,
        )
        topo_walker = {
            "epoch_utc": "2026-12-29T12:00:00.000Z",
            "window_s": 90.0,
            "ue_position_lla": {"latitude_deg": ue_lat, "longitude_deg": ue_lon, "altitude_m": ue_alt},
            "satellites": [
                {
                    "pci": 1,
                    "orbit": {
                        "type": "walker_circular",
                        "r_sat_m": r_sat,
                        "n_mean_rad_s": n_mean,
                        "inc_rad": inc_r,
                        "raan_rad": raan,
                        "u_start_rad": u0,
                    },
                },
                {
                    "pci": 2,
                    "orbit": {
                        "type": "walker_circular",
                        "r_sat_m": r_sat,
                        "n_mean_rad_s": n_mean,
                        "inc_rad": inc_r,
                        "raan_rad": raan,
                        "u_start_rad": u0 - 0.02,
                    },
                },
            ],
        }
        sched_w = hc.derive_t1_schedule_from_topology(topo_walker, [(1, 2)], min_dwell_s=6.0)
        self.assertIn((1, 2), sched_w)
        self.assertGreaterEqual(sched_w[(1, 2)].t1_threshold_s, 6.0)
        self.assertLessEqual(sched_w[(1, 2)].t1_threshold_s, 90.0)

        # Valida também contra o arquivo TLE real do repositório.
        tle_path = ROOT / "configs" / "tle" / "sample_leo_5sat.tle"
        lines = [ln.strip() for ln in tle_path.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.strip().startswith("#")]
        self.assertGreaterEqual(len(lines), 6)
        topo_tle = {
            "epoch_utc": "2026-12-29T12:00:00.000Z",
            "window_s": 90.0,
            "ue_position_lla": {"latitude_deg": ue_lat, "longitude_deg": ue_lon, "altitude_m": ue_alt},
            "satellites": [
                {"pci": 1, "orbit": {"type": "tle_sgp4", "line1": lines[1], "line2": lines[2]}},
                {"pci": 2, "orbit": {"type": "tle_sgp4", "line1": lines[4], "line2": lines[5]}},
            ],
        }
        sched_t = hc.derive_t1_schedule_from_topology(topo_tle, [(1, 2)], min_dwell_s=6.0)
        self.assertIn((1, 2), sched_t)
        self.assertGreaterEqual(sched_t[(1, 2)].t1_threshold_s, 6.0)
        self.assertLessEqual(sched_t[(1, 2)].t1_threshold_s, 90.0)


class TestEventD1EvaluatorAndGeometry(unittest.TestCase):
    def test_nadir_ecef_and_distinct_ue_distances(self) -> None:
        # Satélite a 600 km sobre Ribeirão Preto
        sat_ecef = hc.lla_to_ecef_tuple(-21.1775, -47.8103, 600000.0)
        nadir = hc.sat_nadir_ecef_m(sat_ecef)
        lat_n, lon_n, alt_n = hc.ecef_to_lla_tuple(nadir)
        self.assertAlmostEqual(lat_n, -21.1775, places=3)
        self.assertAlmostEqual(lon_n, -47.8103, places=3)
        self.assertAlmostEqual(alt_n, 0.0, places=0)

        # Dois UEs distintos dentro de R=5 km devem ter distâncias 3D diferentes ao nadir.
        ue1 = hc.lla_to_ecef_tuple(-21.1775, -47.8103, 546.0)
        ue2 = hc.lla_to_ecef_tuple(-21.1400, -47.7800, 546.0)
        d1 = hc.distance_3d_m(ue1, nadir)
        d2 = hc.distance_3d_m(ue2, nadir)
        self.assertLess(d1, 1000.0)
        self.assertGreater(d2, 4000.0)
        self.assertNotAlmostEqual(d1, d2, places=1)

    def test_dual_condition_hysteresis_and_ttt(self) -> None:
        ev = hc.EventD1Evaluator(thresh1_m=340000.0, thresh2_m=340000.0, hysteresis_m=5000.0, ttt_ms=200.0)
        # Apenas condição 1 satisfeita: não dispara.
        self.assertFalse(ev.evaluate(360000.0, 350000.0, t_s=0.0))
        self.assertFalse(ev.evaluate(360000.0, 350000.0, t_s=1.0))

        # Ambas satisfeitas com folga de histerese: inicia TTT.
        self.assertFalse(ev.evaluate(350000.0, 330000.0, t_s=2.0))
        self.assertFalse(ev.evaluate(350000.0, 330000.0, t_s=2.1))
        self.assertTrue(ev.evaluate(350000.0, 330000.0, t_s=2.25))

        # Zona morta: preserva estado.
        self.assertTrue(ev.evaluate(342000.0, 338000.0, t_s=2.4))

        # Saída por condição 2 (ml2 - hys > thresh2): reseta.
        self.assertFalse(ev.evaluate(350000.0, 350000.0, t_s=2.5))


class TestM9MetricsExtractor(unittest.TestCase):
    def test_extract_and_aggregate(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            ipc_dir = base / "ipc"
            log_dir = base / "logs"
            ipc_dir.mkdir()
            log_dir.mkdir()

            # Logs sintéticos no formato exato de ocudu/lib/xnap e ocudu/lib/ngap.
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
            (ipc_dir / "oaiue_ue1_stdout.log").write_text("Initial sync successful, PCI: 2\n", encoding="utf-8")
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
            events_path.write_text(
                json.dumps(
                    {
                        "ho_mode": "a3",
                        "hops": [
                            {
                                "hop": 1,
                                "ue_idx": 1,
                                "serving_pci": 1,
                                "target_pci": 2,
                                "t_trigger": 1798545610.090,
                                "t_ramp_start": 1798545610.160,
                                "trigger_time_s": 10.09,
                                "trigger_condition_met": True,
                                "trigger_condition_reason": "event_a3_3gpp_ts38331",
                                "serving_elev_deg": 45.0,
                                "target_elev_deg": 48.0,
                                "serving_dist_ref_km": 350.0,
                                "target_dist_ref_km": 310.0,
                                "serving_snr_db": 11.0,
                                "target_snr_db": 12.1,
                                "ho_confirmed": True,
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            summary = mm.extract_mode_metrics("a3", ipc_dir, log_dir, events_path, ping_count=3)
            self.assertEqual(summary["xnap_prep_ms"], 40.0)
            self.assertEqual(summary["ngap_path_switch_ms"], 20.0)
            self.assertEqual(summary["cp_ho_latency_ms"], 250.0)
            self.assertEqual(summary["hit_ms"], 700.0)
            self.assertEqual(summary["sample_slip"], 0)
            self.assertEqual(summary["eff_msps"], 7.68)
            self.assertEqual(summary["meas_reports_total"], 1)
            self.assertEqual(summary["rlf_reestablishments"], 0)

            agg = mm.aggregate_summaries(log_dir, ["a3"])
            self.assertEqual(len(agg["modes"]), 1)
            self.assertTrue((log_dir / "m9_comparison.csv").exists())
            self.assertTrue((log_dir / "m9_summary.json").exists())


if __name__ == "__main__":
    unittest.main()
