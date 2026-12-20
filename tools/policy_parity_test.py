#!/usr/bin/env python3
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    generator, checker = sys.argv[1:]
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run([generator, directory], check=True)
        model = str(root / 'model.ebdt')

        def run(name, expected=0):
            result = subprocess.run([checker, model, str(root / name)], stdout=subprocess.PIPE)
            assert result.returncode == expected, result.stdout
            return result.stdout.decode()

        golden = root / 'golden_vectors.json'
        assert 'maxError=0 ' in run(golden.name)
        doc = json.loads(golden.read_text())
        row = doc['vectors'][0]
        row['expected'][0] += 0.001
        golden.write_text(json.dumps(doc))
        run(golden.name, 1)
        row.update(baseline=[0]*6, ratedKw=30, price=1, seconds=3600)
        row['features'][30:32] = [1, 1]
        row['features'][36:38] = [1, 0.5]
        row['features'][42:44] = [-3, 3]
        doc['snapshots'] = doc.pop('vectors')
        (root / 'history.json').write_text(json.dumps(doc))
        fields = row['features'] + row['valid'] + row['baseline'] + [30, 1, 3600]
        (root / 'history.csv').write_text(','.join(map(str, fields)) + '\n')
        result = run('history.json')
        print(result)
        assert result == run('history.csv')
        assert 'safetyClips=1' in result and 'priorityInversions=0' in result
        assert 'savings=2.7' in result and 'maxRuleDeltaKw=0.9' in result
        row['valid'][24] = 0
        (root / 'bad.json').write_text(json.dumps(doc))
        run('bad.json', 2)


if __name__ == '__main__':
    main()
