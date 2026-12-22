"""同时更换两份合同和站级限制，并验证回退到旧合同后规则可接管。"""
from pathlib import Path
import subprocess
import sys
import tempfile

import export_ebdt as ebdt


def main(binary, fixture):
    with tempfile.TemporaryDirectory() as work:
        limits, models = Path(work)/"site", Path(work)/"models"
        limits.mkdir()
        for version, schema in enumerate((ebdt.SCHEMA, ebdt.V2), 1):
            dest = models/"releases"/f"v{version}"
            dest.mkdir(parents=True)
            values = [.25, 0, 0, 0, 0, 0, 1]
            forests = [[{"leaf": y}] for y in values]
            model = ebdt.encode_ebdt(forests, version, schema=schema)
            width = ebdt.DIMENSIONS[schema]
            vector = dict(name="dual", features=[0]*width, valid=[True]*width, expected=values)
            golden = ebdt.json_bytes(dict(ebdt.contract(schema), vectors=[vector]))
            meta = ebdt.json_bytes(ebdt.manifest(version, model, golden, ebdt.utc_now(), ["EXAMPLE_01"]))
            for name, data in zip(("model.ebdt", "golden_vectors.json", "model_manifest.json", ".verified"),
                                  (model, golden, meta, ebdt.digest(meta).encode())):
                (dest/name).write_bytes(data)
        subprocess.run([binary, fixture, limits, models, "dual"], check=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
