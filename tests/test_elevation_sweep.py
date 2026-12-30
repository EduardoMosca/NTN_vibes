"""Testes unitários da varredura de elevação LEO (10°–90°, CQI e MCS reais OCUDU MAC)."""

from __future__ import annotations

import json
import math
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RAN_DIR = ROOT / "ran"
SCRIPTS_DIR = ROOT / "scripts"
for d in (str(RAN_DIR), str(SCRIPTS_DIR)):
    if d not in sys.path:
        sys.path.insert(0, d)

import elevation_metrics as em  # type: ignore
import elevation_sweep_publisher as esp  # type: ignore
import plot_elevation_cqi_mcs as pem  # type: ignore


class TestElevationSweepGeometry(unittest.TestCase):
    def test_slant_range_exact_leo_600km(self) -> None:
        d10_km = esp.slant_range_m(10.0) / 1000.0
        d90_km = esp.slant_range_m(90.0) / 1000.0
        self.assertAlmostEqual(d10_km, 1931.76, delta=0.5)
        self.assertAlmostEqual(d90_km, 600.0, places=6)
        self.assertGreater(d10_km, esp.slant_range_m(30.0) / 1000.0)
        self.assertGreater(esp.slant_range_m(30.0), esp.slant_range_m(60.0))
        self.assertAlmostEqual(esp.one_way_delay_us(esp.slant_range_m(90.0)), 2001.3845, delta=0.05)

    def test_sat_ecef_preserves_distance_and_elevation(self) -> None:
        lat, lon, alt = -21.1775, -47.8103, 546.0
        ue_ecef = esp.lla_to_ecef(lat, lon, alt)
        _, _, up = esp.enu_basis_ecef(lat, lon)
        for elev in (10.0, 30.0, 60.0, 90.0):
            sat_pos, d_m = esp.sat_ecef_for_elevation(lat, lon, alt, elev)
            rho = sat_pos - ue_ecef
            norm_m = float((rho @ rho) ** 0.5)
            self.assertAlmostEqual(norm_m, d_m, places=3)
            elev_chk = math.degrees(math.asin(float((rho / norm_m) @ up)))
            self.assertAlmostEqual(elev_chk, elev, places=4)

    def test_elevation_sequence_default_17_points(self) -> None:
        seq = esp.build_elevation_sequence(90.0, 10.0, 5.0)
        self.assertEqual(len(seq), 17)
        self.assertEqual(seq[0], 90.0)
        self.assertEqual(seq[-1], 10.0)
        seq_up = esp.build_elevation_sequence(10.0, 90.0, 5.0)
        self.assertEqual(seq_up, list(reversed(seq)))


class TestElevationMetricsAndPlot(unittest.TestCase):
    def test_parse_ocudu_mac_log_and_eng_bps(self) -> None:
        self.assertAlmostEqual(em.parse_eng_bps_to_mbps("1.85Mbps"), 1.85, places=4)
        self.assertAlmostEqual(em.parse_eng_bps_to_mbps("950.0kbps"), 0.95, places=4)
        self.assertAlmostEqual(em.parse_eng_bps_to_mbps("0bps"), 0.0, places=6)

        with tempfile.TemporaryDirectory() as td:
            gnb_log = Path(td) / "gnb.log"
            gnb_log.write_text(
                "2026-12-30T15:00:02.000000 [SCHED] [I] Scheduler UE ue=0 pci=1 rnti=0x4601 metrics: "
                "cqi=9 dl_ri=1.0 dl_mcs=12 dl_brate=1.50Mbps dl_nof_ok=18 dl_nof_nok=2 dl_error_rate=10% "
                "dl_bs=0 dl_nof_prbs=120 pusch_snr_db=5.5 pusch_rsrp_db=-45.0 ul_ri=1.0 ul_mcs=8 "
                "ul_brate=620.0kbps ul_nof_ok=19 ul_nof_nok=1 ul_error_rate=5%\n"
                "2026-12-30T15:00:03.000000 [SCHED] [I] Scheduler UE ue=0 pci=1 rnti=0x4601 metrics: "
                "cqi=10 dl_ri=1.0 dl_mcs=14 dl_brate=1.60Mbps dl_nof_ok=20 dl_nof_nok=0 dl_error_rate=0% "
                "dl_bs=0 dl_nof_prbs=100 pusch_snr_db=6.5 pusch_rsrp_db=-44.0 ul_ri=1.0 ul_mcs=10 "
                "ul_brate=700.0kbps ul_nof_ok=20 ul_nof_nok=0 ul_error_rate=0%\n",
                encoding="utf-8",
            )
            recs = em.parse_ocudu_mac_log(gnb_log)
            self.assertEqual(len(recs), 2)
            self.assertAlmostEqual(recs[0]["dl_mcs"], 12.0)
            self.assertAlmostEqual(recs[0]["ul_mcs"], 8.0)
            self.assertAlmostEqual(recs[0]["dl_bler_pct"], 10.0)
            self.assertAlmostEqual(recs[0]["ul_bler_pct"], 5.0)
            self.assertAlmostEqual(recs[0]["dl_brate_mbps"], 1.5)
            self.assertAlmostEqual(recs[0]["ul_brate_mbps"], 0.62)
            self.assertAlmostEqual(recs[1]["ul_sinr_db"], 6.5)

    def test_align_temporal_windows_and_plot_fig14(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            t0 = 1798642800.0  # 2026-12-30T15:00:00Z
            sched_p = base / "elevation_schedule.json"
            sched_p.write_text(
                json.dumps(
                    {
                        "altitude_km": 600.0,
                        "earth_radius_km": 6371.0,
                        "mono_to_epoch_offset_s": t0 - 100.0,
                        "steps": [
                            {
                                "step_idx": 0,
                                "elevation_deg": 90.0,
                                "slant_range_km": 600.0,
                                "one_way_delay_us": 2001.4,
                                "fspl_dl_db": 154.8,
                                "t_start": t0,
                                "t_end": t0 + 8.0,
                            },
                            {
                                "step_idx": 1,
                                "elevation_deg": 10.0,
                                "slant_range_km": 1931.76,
                                "one_way_delay_us": 6443.7,
                                "fspl_dl_db": 164.96,
                                "t_start": t0 + 8.0,
                                "t_end": t0 + 16.0,
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            gnb_log = base / "gnb.log"
            gnb_log.write_text(
                "2026-12-30T15:00:03.000000 Scheduler UE ue=0 pci=1 rnti=0x4601 metrics: "
                "cqi=15 dl_mcs=24 dl_brate=1.50Mbps dl_nof_ok=20 dl_nof_nok=0 pusch_snr_db=16.5 ul_mcs=20 ul_brate=800kbps ul_nof_ok=20 ul_nof_nok=0\n"
                "2026-12-30T15:00:05.000000 Scheduler UE ue=0 pci=1 rnti=0x4601 metrics: "
                "cqi=14 dl_mcs=22 dl_brate=1.45Mbps dl_nof_ok=19 dl_nof_nok=1 pusch_snr_db=15.5 ul_mcs=18 ul_brate=780kbps ul_nof_ok=18 ul_nof_nok=2\n"
                "2026-12-30T15:00:12.000000 Scheduler UE ue=0 pci=1 rnti=0x4601 metrics: "
                "cqi=6 dl_mcs=6 dl_brate=0.90Mbps dl_nof_ok=17 dl_nof_nok=3 pusch_snr_db=2.0 ul_mcs=4 ul_brate=350kbps ul_nof_ok=16 ul_nof_nok=4\n",
                encoding="utf-8",
            )
            ue_log = base / "ue.log"
            ue_log.write_text(
                "104.000000 [NR_MAC] I     DL Chan: SSB 0 SINR 18.0 dB RSRP -30 dBm, RI 1 CQI 15 CSI-RS RSRP -30 dBm\n"
                "112.000000 [NR_MAC] I     DL Chan: SSB 0 SINR 4.0 dB RSRP -42 dBm, RI 1 CQI 6 CSI-RS RSRP -42 dBm\n"
                "113.000000 [NR_MAC] I     DL Chan: SSB 0 SINR -2.0 dB RSRP -140 dBm, RI 1 CQI: N/A\n",
                encoding="utf-8",
            )
            ch_log = base / "ch.log"
            ch_log.write_text(
                "[STATS] eff_msps=7.68 sample_slip=0 elev=90.0 snr_dl_db=18.40\n"
                "[STATS] eff_msps=7.68 sample_slip=0 elev=10.0 snr_dl_db=4.20\n",
                encoding="utf-8",
            )

            res = em.align_and_aggregate(sched_p, gnb_log, ue_log, ch_log, profile="rural", settle_s=1.5)
            self.assertEqual(res["mcs_source"], "ocudu_mac_real")
            self.assertEqual(res["sample_slip"], 0)
            # Deve sair ordenado crescente: 10° primeiro, 90° por último.
            self.assertEqual([p["elevation_deg"] for p in res["points"]], [10.0, 90.0])
            p10, p90 = res["points"]
            self.assertAlmostEqual(p10["dl_mcs_mean"], 6.0)
            self.assertAlmostEqual(p10["ul_mcs_mean"], 4.0)
            self.assertAlmostEqual(p10["ue_cqi_mean"], 6.0)
            self.assertAlmostEqual(p90["dl_mcs_mean"], 23.0)
            self.assertAlmostEqual(p90["dl_mcs_std"], 1.0)
            self.assertAlmostEqual(p90["ul_mcs_mean"], 19.0)
            self.assertAlmostEqual(p90["ue_cqi_mean"], 15.0)
            self.assertAlmostEqual(p90["channel_snr_dl_db_mean"], 18.4)

            csv_p, json_p = em.save_outputs(res, base / "logs", "rural")
            self.assertTrue(csv_p.exists())
            self.assertTrue(json_p.exists())
            png_p, pdf_p = pem.plot_elevation_sweep(csv_p, base / "figs", title_profile="rural")
            self.assertTrue(png_p.exists() and png_p.stat().st_size > 1000)
            self.assertTrue(pdf_p.exists() and pdf_p.stat().st_size > 1000)


if __name__ == "__main__":
    unittest.main()
