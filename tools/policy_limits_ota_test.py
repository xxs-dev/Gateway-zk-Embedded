"""隔离试验只使用临时签名和临时安装树。"""
import base64
import hashlib
import importlib.util
import io
import json
import os
import subprocess
import tarfile
import time
import unittest
from unittest.mock import patch

import production_role_policy_test as fixtures


def digest(data):
    return hashlib.sha256(data).hexdigest()


class PolicyLimitsOta(unittest.TestCase):
    def setUp(self):
        fixtures.PolicyModelOtaTest.setUp(self)
        self.site = self.home / "data/policy-site"
        self.site.mkdir(parents=True)
        self.config = json.loads((fixtures.ROOT / "tools/policy_training/site_trueExport.json").read_bytes())
        self.config["machineCode"] = "test"
        self.approved = self.site / "approved.json"
        self.approved.write_bytes(json.dumps(self.config).encode())
        self.script = self.bin / "runtime-upgrade-guard.py"
        spec = importlib.util.spec_from_file_location("private_guard", str(self.script))
        self.guard = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.guard)

    digest = fixtures.PolicyModelOtaTest.digest

    def sign(self, data):
        return subprocess.check_output(["openssl", "dgst", "-sha256", "-sign", self.key], input=data)

    def package_args(self, revision, base="0"*64, fault=None):
        job = "site-"+str(revision)
        version = "r"+str(revision)
        self.config["revision"] = revision
        raw = json.dumps(self.config).encode()
        self.sha = digest(raw)
        inventory = (self.sha+"  policy_site_limits.json\n").encode()
        manifest = dict(packageType="policyLimits", operation="apply", siteId=self.config["siteId"],
                        machineCode="test", revision=revision, jobId=job, version=version,
                        sha256=self.sha, baseSha=base, filesSha256=digest(inventory),
                        approvedSha256=digest(self.approved.read_bytes()), expiresAt=int(time.time())+600)
        if fault == "expired":
            manifest["expiresAt"] = 1
        if fault == "restart":
            manifest["restart"] = ["gateway-services.service"]
        desc = json.dumps(manifest).encode()
        files = {"manifest.json": desc, "manifest.sig": self.sign(desc),
                 "policy_site_limits.json": raw, "FILES.sha256": inventory}
        if fault == "manifest":
            files["manifest.sig"] = b"invalid"
        if fault == "checksum":
            files["FILES.sha256"] += inventory
        if fault == "extra":
            files["unexpected"] = b"extra"
        archive = self.home / (version+".tar.gz")
        with tarfile.open(str(archive), "w:gz") as pack:
            for name, content in files.items():
                info = tarfile.TarInfo(name)
                info.size = len(content)
                pack.addfile(info, io.BytesIO(content))
        outer = ("edge-ota-v1\njobId={}\nmachineCode=test\npackageType=policyLimits\n"
                 "version={}\nsha256={}\nsize={}\n".format(job, version, digest(archive.read_bytes()),
                                                         archive.stat().st_size))
        self.env["OTA_LIMITS_SIGNATURE"] = base64.b64encode(self.sign(outer.encode())).decode()
        if fault == "outer":
            self.env["OTA_LIMITS_SIGNATURE"] = "AAAA"
        self.args = [str(archive), version, job, str(self.home / "backup"), str(self.home / "staging")]
        return [str(archive), job, version]

    def run_script(self, success=True, rollback=False):
        script = "ota-rollback.sh" if rollback else "ota-apply.sh"
        command = ["sh", str(self.bin / script)]+self.args
        result = subprocess.run(command, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual(result.returncode == 0, success, result.stdout.decode())
        self.assertFalse((self.home / "restarted").exists())
        self.assertFalse(self.models.exists())

    def test_publish(self):
        args = self.package_args(17)
        dry = self.guard.site_command("policy-dry-run", args)
        self.assertEqual(dry["revision"], 17)
        self.assertFalse((self.site / "current").exists())
        self.run_script()
        self.assertEqual(os.readlink(str(self.site / "current")), "17")
        self.assertFalse((self.home / "staging/current_version.txt").exists())
        if os.environ.get("POLICY_TEST_STORE"):
            subprocess.run([os.environ["POLICY_TEST_STORE"], str(self.approved), str(self.site), "17"], check=True)
        with patch.dict(os.environ, self.env):
            self.assertTrue(self.guard.site_command("policy-apply", args)["replayed"])
        self.run_script(False, True)
        for revision in (18, 19):
            self.package_args(revision, self.sha)
            self.run_script()
        self.assertEqual({p.name for p in self.site.iterdir() if p.name.isdecimal()}, {"18", "19"})
        self.assertEqual(self.guard.site_command("policy-status", [])["desiredRevision"], 19)
        fixtures.policy._files(self.runtime)
        (self.site / "current/FILES.sha256").write_bytes(b"corrupt")
        with self.assertRaises(fixtures.policy.RolePolicyError):
            fixtures.policy._files(self.runtime)

    def test_rejection(self):
        self.package_args(17)
        self.run_script()
        base = self.sha
        for revision, fault in enumerate(("expired", "restart", "manifest", "checksum", "extra", "outer"), 18):
            self.package_args(revision, base, fault)
            self.run_script(False)
        self.package_args(25)
        self.run_script(False)
        self.config["capacity"]["ratedKw"] = 100
        self.package_args(26, base)
        self.run_script(False)
        self.assertEqual(os.readlink(str(self.site / "current")), "17")

    def test_interrupted(self):
        self.package_args(17)
        self.run_script()
        base = self.sha
        original = self.guard.site_phase
        for revision, fault in enumerate(("prepared", "staged", "renamed", "before_commit", "committed"), 18):
            args = self.package_args(revision, base)

            def interrupted(root, tx, phase):
                if phase == "committed" and fault == "before_commit":
                    raise InterruptedError
                original(root, tx, phase)
                if phase == fault:
                    raise InterruptedError

            with patch.object(self.guard, "site_phase", interrupted), patch.dict(os.environ, self.env):
                with self.assertRaises(InterruptedError):
                    self.guard.site_command("policy-apply", args)
            result = self.guard.site_command("policy-recover", [])
            committed = fault in ("before_commit", "committed")
            self.assertEqual(result["transaction"]["phase"], "committed" if committed else "aborted")
            self.assertEqual(result["desiredRevision"], revision if committed else 17)
            if committed:
                base = self.sha


if __name__ == "__main__":
    unittest.main()
