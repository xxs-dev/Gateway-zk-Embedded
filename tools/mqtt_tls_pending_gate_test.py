#!/usr/bin/env python3
"""Offline MQTT enrollment checks with a private runtime and no system manager."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

DEPLOY = Path(__file__).resolve().parents[1] / 'deploy'
UNITS = ('mqtt-driver', 'mqtt-forwarder', 'mqtt-tls-tunnel')


class PendingGateTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='gz-pending-')
        self.addCleanup(temp.cleanup)
        self.home = Path(temp.name)
        runtime = self.home / 'config/runtime'
        self.app = runtime / 'apps/mqtt-service.json'
        self.app.parent.mkdir(parents=True)
        self.gate = runtime / 'tls/.mqtt-tls-pending'
        self.gate.parent.mkdir()
        self.gate.write_text('1\n')
        self.env = dict(os.environ, GATEWAY_HOME=str(self.home), APP_CONFIG=str(self.app),
                        CAMERA_CONFIG='', MONITOR_CONFIG='', TMPDIR=str(self.home))
        self.tls = dict(caFile=str(self.home / 'ca'), certFile=str(self.home / 'cert'), keyFile=str(self.home / 'key'))

    def run_sh(self, script, *args, rc=0):
        result = subprocess.run(['sh', str(script), *args], env=self.env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15)
        self.assertEqual(rc, result.returncode, result.stdout)
        return result.stdout

    def smoke(self, broker, tls, rc):
        self.app.write_text(json.dumps(dict(mqtt=dict(enabled=True, broker=broker, tls=tls))))
        output = self.run_sh(DEPLOY / 'production-smoke-test.sh', '--mqtt-transport', rc=rc)
        state = 'pending' if self.gate.exists() else 'ready'
        self.assertIn('mqttTls=' + state + '\nsummary: ', output)
        self.assertRegex(output, r'fail=[1-9]\d* pending=\d+' if rc == 1 else r'fail=0 pending=[1-9]\d*')
        return output

    def test_templates(self):
        for name in UNITS:
            text = (DEPLOY / (name + '@.service')).read_text().split('[Unit]')[1].split('[Service]')[0]
            self.assertIn('ConditionPathExists=!/opt/modbus-gateway/config/runtime/tls/.mqtt-tls-pending', text.splitlines())

    def test_missing_material(self):
        for broker in ('', 'ssl://example.invalid:8883'):
            self.gate.touch()
            output = self.smoke(broker, self.tls, 3)
            for msg in ('TLS CA file missing', 'TLS client certificate missing', 'TLS client key missing'):
                self.assertIn(msg, output)
            self.gate.unlink()
            self.smoke(broker, self.tls, 1)

    def test_bad_config_is_not_pending(self):
        for broker, tls in [('tcp://example.invalid:1883', {}), ('ws://example.invalid', {}),
                            ('ssl://example.invalid', dict(self.tls, insecureSkipVerify=True)),
                            ('', dict(self.tls, insecureSkipVerify=True)), ('', dict(self.tls, keyFile=''))]:
            with self.subTest(broker=broker, tls=tls):
                self.smoke(broker, tls, 1)
        (self.home / 'cert').write_text('not a certificate')
        self.assertIn('not a PEM certificate', self.smoke('ssl://example.invalid', self.tls, 1))

    def test_list(self):
        self.app.write_text(json.dumps(dict(mqtt=dict(enabled=True, broker='tcp://127.0.0.1:1884'),
                                            mqttDriver=dict(enabled=True), mqttForward=dict(enabled=True))))
        (self.gate.parent / 'mqtt-service-stunnel.conf').write_text('accept = 127.0.0.1:1884\n')
        (self.app.parent / 'monitor-service.json').write_text('{"systemMonitor":{"enabled":true}}')
        launcher = DEPLOY / 'gateway-services.sh'
        pending = self.run_sh(launcher, 'list').splitlines()
        self.assertIn('system-monitor@monitor-service.service', pending)
        self.assertFalse(any(line.startswith('mqtt-') for line in pending))
        self.gate.unlink()
        ready = self.run_sh(launcher, 'list').splitlines()
        for name in UNITS:
            unit = next(line for line in ready if line.startswith(name + '@'))
            self.assertIn('# withheld (MQTT TLS enrollment pending): ' + unit, pending)

    def test_upgrade_list_and_failure_status(self):
        launcher = self.home / 'gateway-services.sh'
        shutil.copyfile(DEPLOY / launcher.name, launcher)
        (self.home / 'data').mkdir()
        (self.home / 'data/runtime-upgrade-stop').touch()
        guard = self.home / 'runtime-upgrade-guard.py'
        guard.write_text('print("mqtt-driver@old.service")\nprint("modbus-rtu@old.service")\n')
        self.gate.unlink()
        self.gate.symlink_to('absent')
        self.assertEqual(['# withheld (MQTT TLS enrollment pending): mqtt-driver@old.service',
                          'modbus-rtu@old.service'], self.run_sh(launcher, 'list').splitlines())
        guard.write_text('raise SystemExit(7)\n')
        self.run_sh(launcher, 'list', rc=7)

    def test_optional_connect_withheld(self):
        source = (DEPLOY / 'production-smoke-test.sh').read_text()
        probe = self.home / 'probe.sh'
        probe.write_text(source[:source.index('if [ "${1:-}" = "--mqtt-transport" ]')] +
                         'check_optional_mqtt_connect\nfinish_smoke\n')
        self.env['MQTT_CONNECT_TEST'] = '1'
        self.assertIn('skipped active MQTT connection test until enrollment', self.run_sh(probe, rc=3))
        self.gate.unlink()
        self.assertIn('MqttDriver not executable', self.run_sh(probe, rc=1))

    def test_init_accepts_only_gated_pending(self):
        source = (DEPLOY / 'production-init.sh').read_text()
        tail = source[source.rindex('if truthy "$INIT_RUN_SMOKE"; then'):]
        (self.home / 'bin').mkdir()
        smoke = self.home / 'bin/production-smoke-test.sh'
        init = self.home / 'init.sh'
        init.write_text('set -eu\ntruthy() { return 0; }\nrequire_file() { test -f "$1"; }\n' + tail)
        self.env.update(INIT_RUN_SMOKE='1', INIT_MQTT_CONNECT_TEST='1')
        smoke.write_text('exit 1\n')
        self.run_sh(init, rc=1)
        smoke.write_text('exit 3\n')
        self.assertIn('completed (MQTT TLS enrollment pending)', self.run_sh(init))
        self.gate.unlink()
        self.run_sh(init, rc=3)
        smoke.write_text('exit 0\n')
        self.assertIn('production init completed', self.run_sh(init))


if __name__ == '__main__':
    unittest.main(verbosity=2)
