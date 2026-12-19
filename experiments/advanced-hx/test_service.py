"""Hardware-independent checks for HX routing and HDMI queue accounting."""
import os
from pathlib import Path
import unittest
from unittest.mock import call, patch

import service


class HxRouting(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ, {}, clear=True)
        env.start()
        self.addCleanup(env.stop)

    def test_board_default_and_override(self):
        with patch.object(Path, "read_bytes", return_value=b"Raspberry Pi 4 Model B Rev 1.1\0"):
            self.assertEqual(service.hx_pipeline(), "auto")
            os.environ["PINDI_HX_PIPELINE"] = "ffmpeg"
            self.assertEqual(service.hx_pipeline(), "ffmpeg")
        del os.environ["PINDI_HX_PIPELINE"]
        with patch.object(Path, "read_bytes", return_value=b"Raspberry Pi 3 Model B Plus\0"):
            self.assertEqual(service.hx_pipeline(), "ffmpeg")
        with patch.object(Path, "read_bytes", side_effect=FileNotFoundError):
            self.assertEqual(service.hx_pipeline(), "ffmpeg")

    def test_auto_fallback_order(self):
        with patch.object(service, "supports_direct_v4l2_drm", return_value=True), \
             patch.object(Path, "is_file", return_value=True), \
             patch.object(service, "play", side_effect=[RuntimeError(), OSError(), 0]) as play:
            with self.assertRaises(SystemExit) as result:
                service.play_hx("camera", "auto")
            self.assertEqual(result.exception.code, 0)
            self.assertEqual(play.call_args_list, [call("camera", mode=mode)
                                                  for mode in ("v4l2_dmabuf", "dmabuf", "nv12_copy")])

    def test_unavailable_direct_and_forced_copy(self):
        with patch.object(service, "supports_direct_v4l2_drm", return_value=False) as probe, \
             patch.object(Path, "is_file", return_value=True), \
             patch.object(service, "play", return_value=0) as play:
            with self.assertRaises(RuntimeError):
                service.play_hx("camera", "direct")
            with self.assertRaises(SystemExit):
                service.play_hx("camera", "auto")
            play.assert_called_once_with("camera", mode="dmabuf")
            os.environ["PINDI_DMABUF"] = "0"
            probe.reset_mock()
            with self.assertRaises(SystemExit):
                service.play_hx("camera", "auto")
            probe.assert_not_called()
            play.assert_called_with("camera", mode="nv12_copy")

    def test_full_ndi_skips_ffmpeg(self):
        with patch.object(service, "supports_direct_v4l2_drm", return_value=True), \
             patch.object(service, "play", side_effect=service.FullNdiSource()) as play:
            with self.assertRaises(service.FullNdiSource):
                service.play_hx("camera", "auto")
            play.assert_called_once_with("camera", mode="v4l2_dmabuf")


    def test_quality_routes_detected_hevc_and_falls_back_on_decoder_error(self):
        with patch.object(service.sys, "argv", ["service.py", "camera"]), \
             patch.object(service, "enable_performance_governor"), \
             patch.object(service, "play_hx", side_effect=service.HevcSource()), \
             patch.object(service, "play", side_effect=RuntimeError("DRM import")) as play, \
             patch.object(service, "exec_standard_player") as fallback:
            service.main()
        play.assert_called_once_with("camera", mode="hevc_dmabuf")
        fallback.assert_called_once_with(["--diag", "--hwdec", "--play", "camera"], "high")

    def test_hevc_opt_out_does_not_probe_devices(self):
        os.environ["PINDI_HEVC"] = "0"
        with patch.object(Path, "glob") as probe:
            self.assertFalse(service.hevc_player_available())
        probe.assert_not_called()

    def test_service_exports_source_name_for_osd(self):
        with patch.object(service.sys, "argv", ["service.py", "Camera One"]), \
             patch.object(service, "enable_performance_governor"), \
             patch.object(service, "play_hx", side_effect=RuntimeError("stop")):
            with self.assertRaises(SystemExit):
                service.main()
        self.assertEqual(os.environ["PINDI_OSD_SOURCE"], "Camera One")


class QueueAccounting(unittest.TestCase):
    def test_replaced_frames_leave_pipeline(self):
        self.assertEqual(service.pending_frames(106, 100, 5), 1)
        self.assertEqual(service.pending_frames(1106, 100, 1005), 1)
        self.assertEqual(service.pending_frames(106, 100, 0), 6)

    def test_asynchronous_samples_do_not_go_negative(self):
        self.assertEqual(service.pending_frames(102, 100, 5), 0)


if __name__ == "__main__":
    unittest.main()
