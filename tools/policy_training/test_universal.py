import math
import struct
import unittest
import zlib

import export_ebdt as ebdt
from policy_schema_v2 import DESCRIPTION, SCHEMA, check_scores, decode, features, label, voltage
from site_teacher import State, evaluate, project
from universal_data import configure


class Universal(unittest.TestCase):
    def setUp(self):
        self.d = configure(0, 0, "blind")
        self.x = [0.]*54
        self.x[15:18] = self.x[24:27] = [230.]*3
        self.x[39:49] = [80, 80, 500, 500]+[200]*6
        self.x[51] = self.x[53] = 1
        self.state = State()

    def test_contract(self):
        self.assertEqual(zlib.crc32(DESCRIPTION.encode()), 0xf87fd180)
        self.assertEqual(len(DESCRIPTION.split("|")[1].split(",")), 63)
        trees = [[dict(leaf=y)] for y in [.5, 0, 0, 0, 0, 0, 1]]
        data = ebdt.encode_ebdt(trees, 1, schema=SCHEMA)
        model = ebdt.EbdtModel(data)
        self.assertEqual(model.infer([0]*63, [False]*63)[0], .5)
        for offset, fmt, value in [(16, "I", ebdt.SCHEMA), (16, "I", 0), (20, "H", 48),
                                   (22, "H", 6), (32, "I", 2), (40, "f", math.nan), (52, "f", 1.1e-5)]:
            bad = bytearray(data)
            struct.pack_into("<"+fmt, bad, offset, value)
            with self.assertRaises(ValueError):
                ebdt.EbdtModel(bad)
        for row in ([0]*48, [0]*64, [math.nan]+[0]*62):
            with self.assertRaises(ValueError):
                model.infer(row, [True]*len(row))
        with self.assertRaises(ValueError):
            ebdt.manifest(1, data, b"", "", [])

    def test_depth_and_last_feature(self):
        def nested(depth):
            node = dict(nodeid=0, leaf=.5)
            for _ in range(depth):
                node = dict(nodeid=0, split="f62", split_condition=0, yes=0, no=1, missing=1,
                            children=[node, dict(nodeid=1, leaf=0.)])
            return [[node]]+[[dict(leaf=0.)] for _ in range(6)]
        model = ebdt.EbdtModel(ebdt.encode_ebdt(nested(8), 2, schema=SCHEMA))
        self.assertEqual(model.infer([-1]*63, [True]*63)[0], .5)
        self.assertEqual(model.infer([-1]*63, [True]*62+[False])[0], 0.)
        with self.assertRaises(ValueError):
            ebdt.encode_ebdt(nested(9), 2, schema=SCHEMA)

    def test_box(self):
        y = [-.5, .5, 0, 0, 0, 0, 1]
        lo, hi = [-4, -4, 2], [8, 8, 6]
        decoded = decode(y, lo, hi)
        self.assertEqual(decoded, [-2, 4, 2])
        self.assertEqual([label(*args) for args in zip(decoded, lo, hi)], y[:3])
        for i, value in [(0, 1.00002), (2, math.nan), (3, -1.1e-5), (6, -1.1e-5)]:
            with self.assertRaises(ValueError):
                check_scores(y[:i]+[value]+y[i+1:])

    def test_frame(self):
        d, x, state = self.d, self.x, self.state
        v = d["voltage"]
        self.assertEqual([voltage(v, y) for y in [198, 210, 212, 238, 243, 255]], [-2, -1, -.5, .5, 1, 2])
        d["tariff"]["price"] = [.4]*4
        d["enabled"][1] = False
        rule = evaluate(d, x, state, 1)
        row = features(d, x, state, rule, 960)
        self.assertEqual(row[:6], [0, 1, 0, 0, 0, 0])
        self.assertEqual(row[50], 0)
        self.assertEqual(row[56:59], [0]*3)
        self.assertEqual(project(d, rule, [1, -1, 0]).steps, (0, 0, 0))
        d["capacity"]["energyKwh"] = 350
        with self.assertRaises(ValueError):
            features(d, x, state, rule, 0)

    def test_net_budget(self):
        self.x[0:3] = [-7.]*3
        rule = evaluate(self.d, self.x, self.state, 1)
        self.assertGreater(sum(rule.steps), 0)
        projected = project(self.d, rule, [-1.]*3)
        self.assertEqual(sum(projected.steps), sum(rule.steps))
