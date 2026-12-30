"""Testes unitários do Marco 10: Wideband n256 (5/10/20 MHz), TR 38.811 e m10_metrics."""

from __future__ import annotations

import csv
import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RAN_DIR = ROOT / "ran"
ORB_DIR = ROOT / "orbital_hypatia_ns3"
for d in (str(RAN_DIR), str(ORB_DIR)):
    if d not in sys.path:
        sys.path.insert(0, d)

import constellation_gen as cg  # type: ignore
import leo_telemetry_publisher as ltp  # type: ignore
import m10_metrics as m10  # type: ignore


def _gscn_to_ssref_hz(gscn: int) -> float | None:
    for m in (1, 3, 5):
        if (gscn - (m - 3) // 2) % 3 == 0:
            n = (gscn - (m - 3) // 2) // 3
            return n * 1_200_000.0 + m * 50_000.0
    return None


class TestWidebandN256Config(unittest.TestCase):
    def test_arfcn_gscn_ssb_math_for_5_10_20_mhz(self) -> None:
        expected = {
            5: (25, 7_680_000.0, 437000, 5464, 437090, 5, 0, 60),
            10: (52, 15_360_000.0, 437000, 5458, 436610, 5, 2, 62),
            20: (106, 30_720_000.0, 437000, 5446, 435650, 5, 6, 66),
        }
        for bw_mhz, (n_rb, srate, dl_arfcn, gscn, ssb_arfcn, off_pa, k_ssb, oai_ssb) in expected.items():
            p = cg.get_wideband_n256_params(bw_mhz)
            self.assertEqual(p["n_rb"], n_rb)
            self.assertEqual(p["srate_hz"], srate)
            self.assertEqual(p["dl_arfcn"], dl_arfcn)
            self.assertEqual(p["gscn"], gscn)
            self.assertEqual(p["ssb_arfcn"], ssb_arfcn)
            self.assertEqual(p["offset_to_point_a"], off_pa)
            self.assertEqual(p["k_ssb"], k_ssb)
            self.assertEqual(p["oai_ssb"], oai_ssb)

            # Verifica banda n256 DL (2170..2200 MHz) e UL (1980..2010 MHz)
            dl_hz = dl_arfcn * 5000.0
            ul_hz = dl_hz + p["ul_offset_hz"]
            self.assertGreaterEqual(dl_hz - (bw_mhz * 1e6) / 2.0, 2_170_000_000.0)
            self.assertLessEqual(dl_hz + (bw_mhz * 1e6) / 2.0, 2_200_000_000.0)
            self.assertGreaterEqual(ul_hz - (bw_mhz * 1e6) / 2.0, 1_980_000_000.0)
            self.assertLessEqual(ul_hz + (bw_mhz * 1e6) / 2.0, 2_010_000_000.0)

            # Verifica GSCN <-> SSB ARFCN <-> pointA <-> --ssb
            ss_ref_hz = _gscn_to_ssref_hz(gscn)
            self.assertEqual(ss_ref_hz, ssb_arfcn * 5000.0)
            point_a_hz = dl_hz - n_rb * 12 * 15_000.0 / 2.0
            self.assertEqual(point_a_hz, p["point_a_hz"])
            f_ssb0_hz = ss_ref_hz - 120 * 15_000.0
            sc_off = int(round((f_ssb0_hz - point_a_hz) / 15_000.0))
            self.assertEqual(sc_off // 12, off_pa)
            self.assertEqual(sc_off % 12, k_ssb)
            self.assertEqual(sc_off, oai_ssb)
            self.assertLessEqual(sc_off + 240, n_rb * 12)

    def test_constellation_gen_outputs_for_5_10_20_mhz(self) -> None:
        for bw_mhz, srate_str, ssb_arfcn in [(5, "7.68", "437090"), (10, "15.36", "436610"), (20, "30.72", "435650")]:
            with tempfile.TemporaryDirectory() as td:
                old = sys.argv
                try:
                    sys.argv = [
                        "constellation_gen.py", "--mode", "walker", "--num-sats", "3",
                        "--bandwidth-mhz", str(bw_mhz), "--out-dir", td,
                    ]
                    cg.main()
                finally:
                    sys.argv = old
                gnb1 = (Path(td) / "gnb_sat1.yml").read_text(encoding="utf-8")
                topo = json.loads((Path(td) / "topology.json").read_text(encoding="utf-8"))
                self.assertIn(f"channel_bandwidth_MHz: {bw_mhz}", gnb1)
                self.assertIn(f"srate: {srate_str}", gnb1)
                self.assertIn(f"base_srate={srate_str}e6", gnb1)
                self.assertIn(f"ssb_arfcn: {ssb_arfcn}", gnb1)
                self.assertEqual(topo["wideband"]["bandwidth_mhz"], bw_mhz)
                if bw_mhz > 5:
                    self.assertIn("coreset0_index: 2", gnb1)
                else:
                    self.assertNotIn("coreset0_index:", gnb1)


class TestTr38811PythonParity(unittest.TestCase):
    def test_tables_and_markov_tracker(self) -> None:
        tr = ltp._Tr38811MarkovTracker("dense-urban", "auto", "ntn-tdl-a", seed=42)
        s0 = tr.step(0.1, 30.0)
        self.assertEqual(s0["channel_profile"], "dense-urban")
        self.assertAlmostEqual(float(s0["p_los"]), 0.493, places=3)
        self.assertIn(s0["los_state"], ("LOS", "NLOS"))
        self.assertIn(s0["tdl_active"], ("NTN-TDL-D", "NTN-TDL-A"))

        tr_nlos = ltp._Tr38811MarkovTracker("urban", "nlos", "ntn-tdl-c", seed=7, los_warmup_s=18.0)
        sn = tr_nlos.step(0.1, 40.0)
        self.assertEqual(sn["los_state"], "NLOS")
        self.assertEqual(sn["tdl_active"], "NTN-TDL-C")
        self.assertEqual(sn["in_warmup"], 0)
        self.assertAlmostEqual(float(sn["clutter_loss_db"]), 27.7, places=2)

        tr_warm = ltp._Tr38811MarkovTracker("dense-urban", "auto", "ntn-tdl-a", seed=11, los_warmup_s=18.0)
        for _ in range(180):
            sw = tr_warm.step(0.1, 10.0)
            self.assertEqual(sw["los_state"], "LOS")
            self.assertEqual(sw["in_warmup"], 1)
        sw_post = tr_warm.step(0.1, 10.0)
        self.assertEqual(sw_post["in_warmup"], 0)
        self.assertEqual(ltp._TR38811_TAU_LOS_S["rural"], 0.5)
        self.assertEqual(ltp._TR38811_TAU_LOS_S["dense-urban"], 3.0)


class TestM10MetricsExtractor(unittest.TestCase):
    def test_extract_and_aggregate(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            ipc_dir = base / "ipc"
            log_dir = base / "logs"
            ipc_dir.mkdir()
            log_dir.mkdir()

            (ipc_dir / "gnb_m10_sat1.log").write_text(
                "PUSCH rnti=0x4601 mcs=12 sinr=11.5 dB crc=OK rsrp=-95.2 dBm\n"
                "PUSCH rnti=0x4601 mcs=10 sinr=9.5 dB crc=KO rsrp=-97.0 dBm\n",
                encoding="utf-8",
            )
            (log_dir / "m10_urban_10mhz_channel.log").write_text("[STATS] eff_msps=15.36 sample_slip=0\n", encoding="utf-8")
            (log_dir / "m10_urban_10mhz_ping.log").write_text(
                "[100.0] 64 bytes from 10.53.1.2: icmp_seq=1 ttl=60 time=120.0 ms\n"
                "[100.7] 64 bytes from 10.53.1.2: icmp_seq=2 ttl=60 time=122.0 ms\n",
                encoding="utf-8",
            )
            with (log_dir / "m10_urban_10mhz_telemetry.csv").open("w", newline="", encoding="utf-8") as f:
                w = csv.writer(f)
                w.writerow(["seq", "los_state", "clutter_loss_db", "shadow_fading_db", "tdl_active"])
                w.writerow([0, "LOS", 0.0, 1.2, "NTN-TDL-D"])
                w.writerow([1, "NLOS", 27.7, -3.4, "NTN-TDL-A"])
            (log_dir / "m10_urban_10mhz_iperf_dl.json").write_text(
                json.dumps({"end": {"sum_received": {"bits_per_second": 48_500_000.0}}}), encoding="utf-8"
            )
            (log_dir / "m10_urban_10mhz_iperf_ul.json").write_text(
                json.dumps({"end": {"sum_received": {"bits_per_second": 18_200_000.0}}}), encoding="utf-8"
            )
            (log_dir / "m10_urban_10mhz_ho_events.json").write_text(
                json.dumps({"expected_hops": 2, "hops": [{"t_trigger": 100.0, "t_ramp_start": 100.05, "ho_confirmed": True}]}),
                encoding="utf-8",
            )
            s = m10.extract_m10_summary("urban", 10, ipc_dir, log_dir, ping_count=2)
            self.assertEqual(s["hops_confirmed"], "1/2")
            self.assertAlmostEqual(s["avg_sinr_db"], 10.5, places=2)
            self.assertAlmostEqual(s["avg_mcs"], 11.0, places=2)
            self.assertAlmostEqual(s["bler_pct"], 50.0, places=2)
            self.assertAlmostEqual(s["los_pct"], 50.0, places=2)
            self.assertAlmostEqual(s["iperf_dl_mbps"], 48.5, places=2)
            self.assertAlmostEqual(s["iperf_ul_mbps"], 18.2, places=2)
            self.assertEqual(s["eff_msps"], 15.36)
            self.assertEqual(s["sample_slip"], 0)
            rows = m10.aggregate_m10(log_dir)
            self.assertEqual(len(rows), 1)
            self.assertTrue((log_dir / "m10_comparison.csv").exists())

    def test_oai_dl_chan_cqi_fallback_visible_los_and_python_probe(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            ipc_dir = base / "ipc"
            log_dir = base / "logs"
            ipc_dir.mkdir()
            log_dir.mkdir()

            # gNB sem campo mcs= -> aciona fallback para CQI do OAI UE
            (ipc_dir / "gnb_m10_sat1.log").write_text("PDSCH: rnti=0x4601 tbs=120\n", encoding="utf-8")
            (ipc_dir / "oaiue_ue1_stdout.log").write_text(
                "    DL Chan: SSB 0 SINR 19.3 dB RSRP -85 dBm, RI 1 CQI 11 CSI-RS RSRP -85 dBm\n"
                "    DL Chan: SSB 0 SINR 15.7 dB RSRP -87 dBm, RI 1 CQI 9 CSI-RS RSRP -87 dBm\n"
                "Initiating RRC re-establishment\n"
                "    DL Chan: SSB 0 SINR -15.0 dB RSRP -140 dBm, RI 1 CQI: N/A\n",
                encoding="utf-8",
            )
            with (log_dir / "m10_rural_20mhz_telemetry.csv").open("w", newline="", encoding="utf-8") as f:
                w = csv.writer(f)
                w.writerow(["seq", "los_state", "clutter_loss_db", "shadow_fading_db", "tdl_active", "in_warmup", "serving_elev_deg"])
                # Warmup (deve ser excluído de los_pct pós-warmup)
                w.writerow([0, "LOS", 0.0, 0.5, "NTN-TDL-D", 1, 55.0])
                # Relay não visível (elev < 10°, deve ser excluído)
                w.writerow([1, "NLOS", 20.0, -5.0, "NTN-TDL-A", 0, -25.0])
                # Pós-warmup visíveis: 3 LOS / 1 NLOS -> 75.0%
                w.writerow([2, "LOS", 0.0, 0.2, "NTN-TDL-D", 0, 52.0])
                w.writerow([3, "LOS", 0.0, 0.1, "NTN-TDL-D", 0, 53.0])
                w.writerow([4, "LOS", 0.0, 0.3, "NTN-TDL-D", 0, 54.0])
                w.writerow([5, "NLOS", 18.6, -2.1, "NTN-TDL-A", 0, 51.0])
            (log_dir / "m10_rural_20mhz_iperf_dl.json").write_text(
                json.dumps({"tool": "python3_tcp_probe", "end": {"sum_received": {"bits_per_second": 91_200_000.0}}}),
                encoding="utf-8",
            )
            (log_dir / "m10_rural_20mhz_iperf_ul.json").write_text(
                json.dumps({"tool": "python3_tcp_probe", "end": {"sum_received": {"bits_per_second": 24_800_000.0}}}),
                encoding="utf-8",
            )
            (log_dir / "m10_rural_20mhz_channel.log").write_text("[STATS] eff_msps=30.72 sample_slip=0\n", encoding="utf-8")
            (log_dir / "m10_rural_20mhz_ping.log").write_text(
                "[100.0] 64 bytes from 10.53.1.2: icmp_seq=1 ttl=60 time=110.0 ms\n", encoding="utf-8"
            )
            s = m10.extract_m10_summary("rural", 20, ipc_dir, log_dir, ping_count=1)
            self.assertAlmostEqual(s["avg_sinr_db"], 17.5, places=2)
            self.assertAlmostEqual(s["avg_rsrp_dbm"], -86.0, places=2)
            self.assertAlmostEqual(s["avg_cqi"], 10.0, places=2)
            self.assertAlmostEqual(s["avg_mcs"], 10.0, places=2)
            self.assertEqual(s["mcs_source"], "oai_cqi_fallback")
            self.assertEqual(s["rlf_reestablishments"], 1)
            self.assertAlmostEqual(s["los_pct"], 75.0, places=2)
            self.assertAlmostEqual(s["los_pct_all_visible"], 80.0, places=2)
            self.assertAlmostEqual(s["iperf_dl_mbps"], 91.2, places=2)
            self.assertAlmostEqual(s["iperf_ul_mbps"], 24.8, places=2)

    def test_ignores_nonfinite_pusch_sinr_and_zero_byte_probe(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            ipc_dir = base / "ipc"
            log_dir = base / "logs"
            ipc_dir.mkdir()
            log_dir.mkdir()

            (ipc_dir / "gnb_m10_sat1.log").write_text(
                "PUSCH: rnti=0x4601 tbs=120 crc=OK sinr=14.0dB\n"
                "PUSCH: rnti=0x4601 tbs=120 crc=OK sinr=10.0dB\n"
                "PUSCH: rnti=0x4601 tbs=120 crc=KO sinr=infdB\n"
                "PUSCH: rnti=0x4601 tbs=120 crc=KO sinr=-infdB\n"
                "PUSCH: rnti=0x4601 tbs=120 crc=KO sinr=nan\n",
                encoding="utf-8",
            )
            phy = m10.parse_gnb_phy_stats(ipc_dir, gnb_prefix="gnb_m10_sat")
            self.assertAlmostEqual(phy["avg_sinr_db"], 12.0, places=2)
            self.assertAlmostEqual(phy["bler_pct"], 0.0, places=2)
            self.assertEqual(phy["crc_samples"], 2)

            p_zero = log_dir / "zero.json"
            p_zero.write_text(
                json.dumps({"tool": "python3_tcp_probe", "bytes": 0, "duration_s": 4.0, "end": {"sum_received": {"bits_per_second": None}}}),
                encoding="utf-8",
            )
            self.assertIsNone(m10.parse_iperf_mbps(p_zero))

            p_bytes = log_dir / "bytes.json"
            p_bytes.write_text(
                json.dumps({"tool": "python3_tcp_probe", "bytes": 500_000, "duration_s": 4.0, "end": {"sum_received": {"bits_per_second": 1_000_000.0}}}),
                encoding="utf-8",
            )
            self.assertAlmostEqual(m10.parse_iperf_mbps(p_bytes), 1.0, places=2)

            p_tiny = log_dir / "tiny.json"
            p_tiny.write_text(
                json.dumps({"tool": "python3_tcp_probe", "bytes": 1000, "duration_s": 4.0, "end": {"sum_received": {"bits_per_second": None}}}),
                encoding="utf-8",
            )
            self.assertAlmostEqual(m10.parse_iperf_mbps(p_tiny), 0.002, places=4)


if __name__ == "__main__":
    unittest.main()
