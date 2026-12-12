"""Verify exit codes, all samples including slow/absent marks, and meter stability evidence."""
import json
import math
import pathlib
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    if sys.argv[1] == '--verify-injection':
        fault = sys.argv[2]
        output = root / 'fault.json'
        proc = subprocess.run([*sys.argv[3:], '--inject', fault, '--output', str(output)], timeout=90)
        report = json.loads(output.read_bytes())
        assert proc.returncode == 1 and not report['pass']
        first = report['traces'][0]
        reason = {'illegal': 'unauthorized', 'outOfBounds': 'outOfBounds',
                  'outletRevoked': 'Revoked', 'unexpectedAck': 'unexpectedMissingAck'}[fault]
        assert first['decision'] == 'Queued' and first['reason'] == reason and report['rejectionCounts'][reason] == 1
        assert first['t1'] >= first['t0'] >= report['meterReadyAt'] and first['t2'] is None
        sent = int(fault == 'unexpectedAck')
        assert report['notSent'] == 4 - sent and report['unexpectedMissingAck'] == sent
        assert report['expectedLostAck'] == 3 and report['missingAck'] == 3 + sent
        assert report['notSent'] == sum(t['writes'] == 0 for t in report['traces'])
        assert report['missingAck'] == sum(t['writes'] > 0 and t['t2'] is None for t in report['traces'])
        assert report['unauthorized'] == int(fault == 'illegal') and report['outOfBounds'] == int(fault == 'outOfBounds')
        assert first['writes'] == sent
        assert report['failedTraceCount'] == 1 and reason in first['violatedCriteria']
        assert all(t['pass'] and not t['violatedCriteria'] for t in report['traces'][1:])
        sys.exit(0)
    for strict in (False, True):
        criteria, output = root / "criteria.json", root / "report.json"
        criteria.write_text(json.dumps({"ackMs": 0.001} if strict else {}))
        proc = subprocess.run([*sys.argv[1:], "--seed", "42", "--criteria", str(criteria), "--output", str(output)], timeout=90)
        report = json.loads(output.read_bytes())
        assert proc.returncode == int(strict) and report['pass'] == (not strict), (proc.returncode, [(t["id"],t["case"]) for t in report["traces"] if not t["pass"]])
        traces = report['traces']
        assert report['fixturePreparationNs'] > 0 and report['meterReadyAt'] <= traces[0]['t0']
        assert report['notSent'] == 3 and report['unexpectedMissingAck'] == 0 and report['expectedLostAck'] == 3
        assert len({t['case'] for t in traces}) == 7 and report['desync'] == report['missingAck'] == 3
        assert report['unauthorized'] == report['outOfBounds'] == 0
        assert all(t['writes'] == 0 and t['t2'] is None for t in traces if t['case'] == 'desync')
        assert all(t['t2'] is None and t['stableAt'] is not None for t in traces if t['case'] == 'lostAck')
        times = sorted((t['t2']-t['t1']) / 1e6 for t in traces if t['t2'] is not None)
        ack = report['statsMs']['ack']
        assert ack['valid'] == len(times) == 27 and ack['expectedMissing'] == 6
        assert report['failedTraceCount'] == ack['exceeded'] == (27 if strict else 0)
        for stat in report['statsMs'].values():
            assert stat['valid'] + stat['missing'] == len(traces)
            assert stat['missing'] == stat['expectedMissing']
        for t in traces:
            assert t['expectedNegative'] == (t['case'] in ('desync', 'lostAck'))
            assert t['violatedCriteria'] == (['ackMs'] if strict and t['t2'] is not None else [])
            assert t['pass'] == (not t['violatedCriteria'])
        assert ack['count'] + ack['missing'] == len(traces) and ack['max'] >= 15
        for key, p in [('p50', .5), ('p95', .95), ('p99.9', .999), ('max', 1)]:
            assert math.isclose(ack[key], times[math.ceil(len(times)*p)-1])
        for t in traces:
            if t['stableAt'] is not None:
                samples = [(p, q) for when, p, q in t['meter'] if t['t3'] <= when <= t['stableAt']]
                assert samples and t['stableAt']-t['t3'] >= 3_000_000
                assert all(abs(p-t['expectedP']) <= .20000001 and abs(q-t['expectedQ']) <= .20000001 for p, q in samples)
