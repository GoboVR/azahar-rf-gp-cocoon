# Licensed under GPLv3 or any later version
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from perflab import parse, summarize, long_frames

ROW = ("[PerfLab1] seq=0 us=1010000 end=0 rss=-1 pool=0,0 vma=10,20 fs=3,1 pl=0,0 "
       "glsl=1,6,6 module=2,7,5 frag=0,0,0 pipe=1,0,0 wait=2,10,8 drop=0 "
       "n=5 frames=16700,33300,50000,100000,100001")
END = ROW.split("n=5 ")[0].replace("seq=0", "seq=1").replace("end=0", "end=1") + "n=0 frames=-"


class TestPerfLab(unittest.TestCase):
    def test_summary(self):
        r = summarize(parse(["some other log", ROW, END]))
        self.assertEqual([r[f"over_{x}_us"] for x in (16700, 33300, 50000, 100000)], [4, 3, 2, 1])
        self.assertEqual(r["p50_us"], 50000)
        self.assertEqual(r["p95_us"], 100001)
        self.assertEqual(r["fs_hit_pct"], 75)
        self.assertIsNone(r["pl_hit_pct"])
        self.assertIsNone(r["rss_peak_bytes"])
        self.assertEqual(r["wait_sum_us"], 20)
        self.assertEqual(r["wait_max_us"], 8)
        self.assertTrue(r["finished"])

    def test_partial(self):
        r = summarize(parse([ROW.replace("drop=0", "drop=2")]))
        self.assertFalse(r["finished"])
        self.assertEqual(r["dropped"], 2)
        self.assertEqual(len(parse([ROW, END[:-5]], allow_partial=True)), 1)
        with self.assertRaises(ValueError):
            parse([ROW, END[:-5], END], allow_partial=True)
        with self.assertRaises(ValueError):
            parse([ROW, END[:-5] + "\n"], allow_partial=True)

    def test_recent_pipeline_hits(self):
        sample = ROW.replace("pl=0,0", "pl=3,1 fast=2")
        r = summarize(parse([sample, END]))
        self.assertEqual(r["pl_hit"], 3)
        self.assertEqual(r["pl_hit_pct"], 75)
        self.assertEqual(r["pl_fast_pct"], 50)
        self.assertEqual(summarize(parse([ROW, END]))["pl_fast"], 0)
        with self.assertRaises(ValueError):
            parse([sample.replace("fast=2", "fast=4")])

    def test_upload(self):
        def convert(line):
            return line.replace("[PerfLab1]", "[PerfLab2]").replace(
                "frames=", "last=5 upload=2,428,300,300,512,1,0,1,55 frames=")
        pair = [convert(ROW), convert(END)]
        report = summarize(parse(pair))
        self.assertEqual(report["upload_bytes"], 856)
        self.assertEqual(report["upload_end"], 300)
        self.assertEqual(report["upload_wait_us"], 110)
        self.assertNotIn("upload_pending", report)
        measured = [s.replace("last=5", "last=5 pending=432") for s in pair]
        self.assertEqual(summarize(parse(measured))["upload_pending"], 432)
        with self.assertRaises(ValueError):
            parse([pair[0], measured[1]])
        with self.assertRaises(ValueError):
            parse([measured[0].replace("pending=432", "pending=513")])
        for lines in ([convert(ROW), END], [convert(ROW).replace("512", "100")]):
            with self.assertRaises(ValueError):
                parse(lines)

    def test_frame(self):
        sample = ("[PerfLab2Frame] id=31 tick=451231 us=250001 gap=0 paused=0 prev=1,2 "
                  "guest=234 off=45 schedule=120 gpu=22 upload=0 readback=1 compile=0 "
                  "pipe=0 render=10 present=2 limiter=0 compose=5 io=2,70,50")
        self.assertEqual(list(long_frames([ROW, sample]))[0]["io_peak_us"], 50)
        self.assertEqual(len(list(long_frames([sample.replace("250001", "100000")]))), 1)
        with self.assertRaises(ValueError):
            list(long_frames([sample.replace("250001", "99999")]))
        with self.assertRaises(ValueError):
            list(long_frames([sample.replace("2,70,50", "2,70,80")]))

    def test_damage(self):
        for lines in ([], [ROW, ROW], [END], [ROW, END, ROW], [ROW[:-7]],
                      [ROW.replace("fs=3,1", "fs=-1,0")], [ROW.replace("n=5", "n=6")],
                      [ROW.replace("vma=10,20", "vma=30,20")]):
            with self.assertRaises(ValueError):
                parse(lines)


if __name__ == "__main__":
    unittest.main()
