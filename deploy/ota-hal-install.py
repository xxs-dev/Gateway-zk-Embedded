#!/usr/bin/python3
"""只处理受信旧式节点的 HAL 升级。恢复证据与下载暂存分开保存。"""
import contextlib
import fcntl
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tarfile
import time
import zipfile

home = Path('/opt/modbus-gateway')
staging = home / 'ota/staging'
backup = home / 'ota/backup'
policy = Path('/etc/edge-gateway-hal')
ledger = Path('/var/lib/edge-gateway-hal')
witnesses = Path('/run/gateway-station')
directories = {}
locks = {}
stack = contextlib.ExitStack()
os.umask(0o077)


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def keep(fd):
    stack.callback(os.close, fd)
    return fd


def directory(path, create=False):
    path = Path(path)
    check(path.is_absolute() and '..' not in path.parts, 'invalid directory')
    parent = None
    for part in (Path('/'), *path.parts[1:]):
        current = Path(part) if parent is None else current / part
        if current not in directories:
            if create:
                try:
                    os.mkdir(part, 0o700, dir_fd=parent)
                    os.fsync(parent)
                except FileExistsError:
                    pass
            fd = keep(os.open(part, os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent))
            info = os.fstat(fd)
            check(not info.st_uid and not info.st_mode & 0o022, 'untrusted directory ' + str(current))
            directories[current] = fd
        parent = directories[current]
    return parent


def private(path):
    parent = directory(path.parent)
    os.mkdir(path.name, 0o700, dir_fd=parent)
    os.fsync(parent)
    check(stat.S_IMODE(os.fstat(directory(path)).st_mode) == 0o700, 'private workspace required')


def verify_directories():
    for path, fd in directories.items():
        check(os.path.samestat(os.fstat(fd), os.lstat(path)), 'directory replaced ' + str(path))


def trusted(fd):
    info = os.fstat(fd)
    check(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and not info.st_uid and
          not info.st_mode & 0o022, 'untrusted file')
    return info


def opened(path):
    return os.open(path.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory(path.parent))


def read(path):
    with os.fdopen(opened(path), 'rb') as stream:
        trusted(stream.fileno())
        return stream.read()


def absent(path):
    try:
        os.stat(path.name, dir_fd=directory(path.parent), follow_symlinks=False)
        return False
    except FileNotFoundError:
        return True


def write(path, data, replace=False, mode=0o600):
    parent = directory(path.parent)
    name = '.install-' + secrets.token_hex(12)
    fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600, dir_fd=parent)
    try:
        with os.fdopen(fd, 'wb') as out:
            out.write(data)
            os.fchmod(out.fileno(), mode)
            os.fsync(out.fileno())
        if replace:
            os.replace(name, path.name, src_dir_fd=parent, dst_dir_fd=parent)
        else:
            os.link(name, path.name, src_dir_fd=parent, dst_dir_fd=parent)
            os.unlink(name, dir_fd=parent)
        os.fsync(parent)
    except BaseException:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(name, dir_fd=parent)
        raise


def lock(path, exclusive=False, wait=False):
    if path not in locks:
        fd = keep(opened(path))
        trusted(fd)
        operation = fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH
        deadline = time.monotonic() + (15 if wait else 0)
        while True:
            try:
                fcntl.flock(fd, operation | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        locks[path] = fd
    fd = locks[path]
    check(os.path.samestat(os.fstat(fd), os.lstat(path)), 'lock replaced ' + path.name)
    trusted(fd)
    return fd


def unique(pairs):
    result = dict(pairs)
    check(len(result) == len(pairs), 'duplicate field')
    return result


def fields(data):
    return unique([line.split('=', 1) for line in data.decode('ascii').splitlines()])


def sealed(data):
    fd = keep(os.memfd_create('hal-install', os.MFD_ALLOW_SEALING | os.MFD_CLOEXEC))
    with os.fdopen(os.dup(fd), 'wb') as output:
        output.write(data)
    fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
                fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL)
    return fd


def helper(name, key):
    data = read(home / 'bin' / name)
    check(digest(data) == frozen[key], 'helper changed ' + name)
    return sealed(data)


def run(fd, *args, python=False):
    command = (['/usr/bin/python3', '-IB'] if python else []) + ['/proc/self/fd/' + str(fd), *args]
    result = subprocess.run(command, pass_fds=(fd,), stderr=subprocess.PIPE, timeout=15)
    if result.returncode:
        detail = result.stderr.decode('utf-8', errors='replace').strip()
        raise ValueError(detail[:384] or 'returned non-zero exit status ' + str(result.returncode))


def authorize(restart):
    # 不能用环境变量授予安装权。重新取得两把锁，按原交接凭证核对台账、实物和审批。
    for prefix in ('guard-', 'physical-'):
        path = witnesses / (prefix + digest(b'gateway-release'))
        if action == 'recover' and absent(path):
            write(path, b'')
        lock(path, True, restart)
    check(read(ledger / 'hal-upgrade.guard') == b'restricted\n', 'invalid persistent guard')
    check(read(ledger / ('executing-' + identity)) == (frozen_hash + '\n').encode() ==
          read(ledger / ('consumed-' + identity)), 'missing dispatch')
    lines = read(ledger / ('handoff-' + identity)).decode().splitlines()
    check(len(lines) == 3 and lines[0] == frozen_hash and lines[2] == digest(read(ledger / 'confirmed.conf')),
          'source or handoff changed')
    for item in lines[1].split(','):
        name, device, inode, expected = item.split(':')
        check(Path(name).name == name, 'invalid material')
        fd = lock(policy / name)
        info = trusted(fd)
        check((info.st_dev, info.st_ino) == (int(device), int(inode)) and
              digest(os.pread(fd, info.st_size, 0)) == expected, 'material changed ' + name)
    check(read(staging / 'ota_active_job.txt') == f'jobId={job}\ntoken={token}\n'.encode(),
          'active task changed')
    intent = json.loads(read(staging / f'ota_job_{job}.json'), object_pairs_hook=unique)
    lease_info = os.stat(f'ota_job_{job}.lock', dir_fd=directory(staging), follow_symlinks=False)
    check(all(intent.get(k) == v for k, v in dict(jobId=job, version=version, token=token,
          leaseDev=str(lease_info.st_dev), leaseInode=str(lease_info.st_ino),
          machineCode=frozen['machine'], halMode='1', lifecycle='inherited-flock-v1').items()), 'intent changed')
    check(read(ledger / 'hal-pending') == pending if restart else absent(ledger / 'hal-pending'),
          'pending transaction conflict')
    if restart:
        check(read(ledger / ('permit-' + identity)) == pending +
              digest(read(ledger / ('plan-' + identity))).encode(), 'restart plan changed')
    run(owner, 'check', job, token)
    run(guard, 'hal-fences', python=True)
    verify_directories()


def unpack(archive, name):
    folder = work / 'payload'
    private(folder)
    # 清单与实际写入字节都从只读签名包取得，工作副本只用于验证解包及运行原有策略。
    values = {}
    seen = set()
    total = 0
    is_zip = name.endswith('.zip')
    with (zipfile.ZipFile(archive) if is_zip else tarfile.open(archive, 'r:gz')) as package:
        for entry in (package.infolist() if is_zip else package):
            path = entry.filename if is_zip else entry.name
            relative = Path(path)
            mode = entry.external_attr >> 16 if is_zip else entry.mode
            regular = (stat.S_IFMT(mode) in (0, stat.S_IFREG, stat.S_IFDIR) if is_zip
                       else entry.isfile() or entry.isdir())
            check(regular and not mode & 0o6000 and not relative.is_absolute() and '..' not in relative.parts
                  and '\\' not in path and relative not in seen and len(seen) < 4096, 'unsafe archive member')
            seen.add(relative)
            if entry.is_dir() if is_zip else entry.isdir():
                continue
            total += entry.file_size if is_zip else entry.size
            check(total <= 512 * 1024 * 1024, 'archive too large')
            with (package.open(entry) if is_zip else package.extractfile(entry)) as stream:
                values[relative] = stream.read()
    if is_zip:
        for path, data in values.items():
            directory((folder / path).parent, True)
            write(folder / path, data)
    else:
        fd = int(archive.split('/')[-1])
        subprocess.run(['tar', '-xzf', archive, '--no-same-owner', '--no-same-permissions',
                        '-C', folder], check=True, pass_fds=(fd,))
    for path, data in values.items():
        check(read(folder / path) == data, 'extracted content changed ' + str(path))
    record_copies(folder, seen if not is_zip else values, name, values)
    return folder, values


def record_copies(folder, members, name, values):
    # 只登记签名包及解包生成的普通文件和目录。额外物料、不同卷或文件被换过时留给人工核对。
    paths = {work, work / name, folder}
    for relative in members:
        path = folder / relative
        paths.add(path)
        while path != folder:
            path = path.parent
            paths.add(path)
    entries = []
    for path in paths:
        info = os.lstat(path)
        relative = b'' if path == work else os.fsencode(path.relative_to(work))
        kind = 'd' if stat.S_ISDIR(info.st_mode) else 'f'
        # 不同运行环境的时间精度可能不同。摘要取自验签包，不能让工作目录里的改写内容混入清单。
        content = '-'
        if kind == 'f':
            content = frozen['sha256'] if path == work / name else digest(values[path.relative_to(folder)])
        entries.append(f'{digest(relative)} {kind} {info.st_dev} {info.st_ino} {info.st_size} {content}\n')
    write(ledger / ('copies-' + identity), pending + digest(''.join(sorted(entries)).encode()).encode())


def plan(folder, values):
    manifest = json.loads(values[Path('manifest.json')], object_pairs_hook=unique)
    check(isinstance(manifest['files'], list) and manifest['files'], 'empty installation plan')
    check(set(manifest['restart']) == {'services'}, 'unapproved restart operation')
    services = manifest['restart']['services']
    check(sorted(services) == sorted(frozen['services'].split(',')), 'restart set differs from approval')
    config = home / 'config'
    tls = config / 'runtime/tls'
    targets = {}
    for rule in manifest.get('cleanBeforeApply', []):
        root = Path(rule['target'])
        check(root in [config / 'runtime' / x for x in ('devices', 'apps', 'logic', 'tls')],
              'unsupported cleanup')
        check(root != tls, 'TLS cleanup requires orchestration')
        patterns = rule.get('patterns', ['*.json'])
        check(isinstance(patterns, list) and all('/' not in p and p for p in patterns), 'invalid cleanup')
        for leaf in os.listdir(directory(root)):
            if any(fnmatch.fnmatchcase(leaf, pattern) for pattern in patterns):
                targets[root / leaf] = None
    for item in manifest['files']:
        src, dst = Path(item['path']), Path(item['target'])
        check(src in values and not src.is_absolute() and '..' not in src.parts, 'invalid source')
        check(config in dst.parents and '..' not in dst.parts and str(dst) == item['target'] and
              tls not in dst.parents and dst != tls and config / 'maintenance-v2' not in dst.parents and
              dst != config / 'runtime/device_identity.json' and config / 'station' not in dst.parents,
              'unsupported orchestration or protected target')
        check(targets.get(dst) is None, 'duplicate target')
        data = values[src]
        check(not item.get('sha256') or digest(data) == item['sha256'].lower(), 'payload hash mismatch')
        if dst.suffix == '.json':
            document = json.loads(data, object_pairs_hook=unique)
            if isinstance(document, dict) and 'ota' in document:
                options = document['ota']
                defaults = dict(applyScript=str(home / 'bin/ota-apply.sh'),
                                rollbackScript=str(home / 'bin/ota-rollback.sh'),
                                signaturePublicKeyPath='/etc/modbus-gateway/ota.pub',
                                requireSignature=True, checksumRequired=True, allowInsecureHttp=False)
                check(all(options.get(k, v) == v and type(options.get(k, v)) == type(v)
                          for k, v in defaults.items()), 'OTA policy change')
        targets[dst] = data
    old = {}
    for dst in targets:
        directory(dst.parent)
        old[dst] = None if absent(dst) else read(dst)
        check(not (old[dst] or b'').startswith(b'\x7fELF') and
              not (targets[dst] or b'').startswith(b'\x7fELF'), 'ELF requires offline upgrade')
    run(guard, 'ota', folder / 'manifest.json', python=True)
    return targets, old, services


def launch(action, allow_fallback):
    # 独立单元不继承描述符。先用摘要固定代码，再在新进程里重新取锁、核对原事务。
    bootstrap = ('import hashlib,sys;data=open(sys.argv[1],"rb").read();'
                 'expected=sys.argv.pop(2);sys.argv.pop(0);'
                 'exec(compile(data,sys.argv[0],"exec")) if hashlib.sha256(data).hexdigest()==expected '
                 'else sys.exit(125)')
    command = ['/usr/bin/python3', '-IB', '-c', bootstrap, str(home / 'bin/ota-hal-install.py'),
               frozen['installerSha256'], action, job, token]
    unit = 'ota-' + action + '-' + identity
    runner = ['systemd-run', '--unit=' + unit, '--collect', '--quiet', '--setenv=EDGE_GATEWAY_HAL=1']
    if action == 'watch':
        runner += ['--property=Restart=on-failure', '--property=RestartSec=3']
    if shutil.which('systemd-run') and not subprocess.call(runner + command):
        return
    check(allow_fallback, 'independent watcher unavailable')
    with open(os.devnull, 'wb') as log:
        subprocess.Popen(['nohup', *command], stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                         start_new_session=True)


def apply(args):
    artifact, requested, _, destination, scratch, _, inherited = args
    check((requested, destination, scratch) == (version, str(backup), str(staging)), 'wrong layout')
    check(os.path.samestat(os.fstat(int(inherited)), os.lstat(staging / f'ota_job_{job}.lock')), 'wrong lease')
    fcntl.flock(int(inherited), fcntl.LOCK_EX | fcntl.LOCK_NB)
    authorize(False)
    check(absent(staging / 'ota-in-progress') and absent(staging / f'health_{job}.txt'), 'previous change')
    barrier = staging / f'ota_barrier_{job}.json'
    state = dict(format='official-ota-apply-barrier-v1', jobId=job, version=version, token=token, state='prepared')
    write(barrier, (json.dumps(state) + '\n').encode())
    private(work)
    private(saved)
    archive = os.environ['OTA_HAL_SNAPSHOT']
    data = Path(archive).read_bytes()
    check(digest(data) == frozen['sha256'] and len(data) == int(frozen['size']), 'artifact changed')
    name = Path(artifact).name
    write(work / name, data, mode=0o400)
    write(saved / name, data, mode=0o400)
    del data
    folder, values = unpack(archive, name)
    targets, old, services = plan(folder, values)
    check(shutil.which('systemctl'), 'systemctl missing')
    for unit in services:
        condition = subprocess.check_output(['systemctl', 'show', '-p', 'ExecCondition', '--value', unit],
                                            timeout=5)
        check(b'/opt/modbus-gateway/bin/runtime-upgrade-guard.py hal-unit ' + unit.encode() in condition,
              'unit guard not loaded ' + unit)
    restart_list = ''.join(unit + '\n' for unit in services).encode()
    write(ledger / (identity + '-restart_services.txt'), restart_list)
    for dst, previous in old.items():
        if previous is not None:
            path = saved / dst.relative_to('/')
            directory(path.parent, True)
            write(path, previous, mode=0o400)
    receipt = {str(dst): [digest(old[dst]) if old[dst] is not None else None,
                          digest(new) if new is not None else None,
                          stat.S_IMODE(os.stat(dst.name, dir_fd=directory(dst.parent),
                                               follow_symlinks=False).st_mode) if old[dst] is not None else None] for dst, new in targets.items()}
    delay = int(os.environ.get('OTA_HEALTH_VERIFY_SEC', 30))
    check(0 <= delay <= 3600, 'invalid health timeout')
    plan_bytes = json.dumps(dict(targets=receipt, delay=delay, services=services,
                                 frozen=frozen_hash), sort_keys=True).encode()
    write(ledger / ('plan-' + identity), plan_bytes)
    write(ledger / ('permit-' + identity), pending + digest(plan_bytes).encode())
    if os.environ.get('OTA_HAL_WATCH') == '1':
        launch('watch', False)
        for _ in range(150):
            if not absent(ledger / ('watching-' + identity)):
                break
            time.sleep(0.05)
        check(read(ledger / ('watching-' + identity)) == (frozen_hash + '\n').encode(), 'watcher not ready')
    for path, data in values.items():
        check(read(folder / path) == data, 'extracted content changed ' + str(path))
    for dst, previous in old.items():
        check(absent(dst) if previous is None else read(dst) == previous, 'destination changed')
    authorize(False)
    write(ledger / 'hal-pending', pending)
    state['state'] = 'runtime-may-change'
    write(barrier, (json.dumps(state) + '\n').encode(), True)
    applied = staging / 'applied_jobs.txt'
    history = b'' if absent(applied) else read(applied)
    check(job.encode() not in history.splitlines(), 'job already applied')
    write(applied, history + (job + '\n').encode(), True)
    write(staging / 'ota-in-progress', f'jobId={job}\nversion={version}\nstagingDir={staging}\n'.encode())
    write(work / 'health_pending.txt', f'jobId={job}\nversion={version}\ntoken={token}\n'.encode())
    write(work / 'applied_state_pending.txt', f'jobId={job}\nversion={version}\nbackupDir={saved}\n'.encode())
    for dst, data in targets.items():
        if data is None:
            parent = directory(dst.parent)
            os.unlink(dst.name, dir_fd=parent)
            os.fsync(parent)
        else:
            write(dst, data, True, 0o600 if dst.suffix == '.key' else 0o644)
    launch('restart', True)


def restart():
    lock(staging / f'ota_job_{job}.lock', True, True)
    authorize(True)
    plan = json.loads(read(ledger / ('plan-' + identity)), object_pairs_hook=unique)
    services = plan['services']
    check(plan['frozen'] == frozen_hash and sorted(services) == sorted(frozen['services'].split(',')) and
          read(ledger / (identity + '-restart_services.txt')) == ''.join(unit + '\n' for unit in services).encode(),
          'restart authorization changed')
    for name, (_, expected, _) in plan['targets'].items():
        check(absent(Path(name)) if expected is None else digest(read(Path(name))) == expected,
              'installed target changed')
    write(ledger / ('restarting-' + identity), pending)
    success = True
    for unit in services:
        authorize(True)
        ticket = witnesses / 'hal-restart'
        write(ticket, pending + (unit + '\n').encode(), True)
        with os.fdopen(opened(ticket), 'rb') as grant:
            fcntl.flock(grant, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if subprocess.call(['systemctl', 'restart', unit]):
                success = False
        os.unlink(ticket.name, dir_fd=directory(witnesses))
    time.sleep(plan['delay'])
    for unit in services:
        if subprocess.call(['systemctl', 'is-active', '--quiet', unit]):
            success = False
    authorize(True)
    if success:
        os.unlink('ota-in-progress', dir_fd=directory(staging))
        os.fsync(directory(staging))
    run(health, '--hal-candidate', staging, job, version, 'healthy' if success else 'failed',
        'none' if success else 'skipped', python=True)


def recover():
    # 仅供独立审批后的离线恢复。必须先停业务，不能把开机动作或旧回退脚本当作授权。
    directory(witnesses, True)
    lock(staging / f'ota_job_{job}.lock', True)
    authorize(True)
    plan_bytes = read(ledger / ('plan-' + identity))
    plan = json.loads(plan_bytes, object_pairs_hook=unique)
    approval = policy / ('restore-' + job + '.conf')
    lock(approval)
    required = pending + (f"approval={frozen['approvalSha256']}\nplan={digest(plan_bytes)}\n"
                          f"mode={frozen['mode']}\ngeneration={frozen['generation']}\nrestore=yes\n").encode()
    check(read(approval) == required and plan['frozen'] == frozen_hash and
          sorted(plan['services']) == sorted(frozen['services'].split(',')), 'restore approval mismatch')
    check(absent(ledger / ('accepted-' + identity)) and absent(ledger / ('completed-' + identity)) and
          absent(staging / f'ota_final_{job}.txt'), 'cannot restore accepted transaction')
    for unit in plan['services']:
        result = subprocess.check_output(['systemctl', 'show', '-p', 'ActiveState', '--value', unit], timeout=5)
        check(result.strip() in (b'inactive', b'failed'), 'stop approved units before restore')
    restored = {}
    for name, (before, after, mode) in plan['targets'].items():
        path = Path(name)
        check(home / 'config' in path.parents and '..' not in path.parts, 'invalid restore target')
        current = None if absent(path) else digest(read(path))
        check(current in (before, after), 'unrecognized current file')
        data = None if before is None else read(saved / path.relative_to('/'))
        check(data is None or digest(data) == before, 'backup hash mismatch')
        restored[path] = (data, mode)
    authorize(True)
    check(read(approval) == required and read(ledger / ('plan-' + identity)) == plan_bytes, 'restore changed')
    for path, (data, mode) in restored.items():
        if data is not None:
            write(path, data, True, mode)
        elif not absent(path):
            os.unlink(path.name, dir_fd=directory(path.parent))
            os.fsync(directory(path.parent))
    for path, (data, _) in restored.items():
        check(absent(path) if data is None else read(path) == data, 'restore incomplete')
    authorize(True)
    health_path = staging / f'health_{job}.txt'
    evidence = ledger / ('restored-' + identity)
    if absent(evidence):
        if not absent(health_path) and absent(ledger / ('candidate-' + identity)):
            write(ledger / ('candidate-' + identity), read(health_path))
        result = dict(format='ota-health-v1', jobId=job, version=version, token=token,
                      status='failed', rollback='succeeded', ts=str(time.time_ns() // 1000000))
        value = (json.dumps(result) + '\n').encode()
        write(health_path, value, True)
        write(evidence, required + f'health={digest(value)}\n'.encode())
    check(read(evidence) == required + f'health={digest(read(health_path))}\n'.encode(), 'restore evidence changed')
    for path in (work / 'health_pending.txt', staging / 'ota-in-progress', ledger / 'hal-pending'):
        if not absent(path):
            os.unlink(path.name, dir_fd=directory(path.parent))
            os.fsync(directory(path.parent))


with stack:
    action, *args = sys.argv[1:]
    job, token = (args[2], args[5]) if action == 'apply' else args
    for value in (job, token):
        check(re.fullmatch(r'[A-Za-z0-9._-]{1,128}', value) and '..' not in value and not value.startswith('.'), 'invalid id')
    identity = digest((job + '\n' + token).encode())
    work, saved = staging / job, backup / job
    try:
        check(os.environ.get('EDGE_GATEWAY_HAL') == '1', 'wrong mode')
        original = read(ledger / ('prepared-' + identity))
        frozen, frozen_hash = fields(original), digest(original)
        version = frozen['target']
        check(re.fullmatch(r'[A-Za-z0-9_-][A-Za-z0-9._-]{0,127}', version) and '..' not in version, 'invalid version')
        pending = f'transaction={identity}\nfrozen={frozen_hash}\n'.encode()
        check(job == frozen['job'] and token == frozen['token'] and
              digest(Path(sys.argv[0]).read_bytes()) == frozen['installerSha256'], 'invalid installer')
        owner = helper('HalOtaOwner', 'ownerSha256')
        if action == 'watch':
            os.set_inheritable(owner, True)
            os.execv('/proc/self/fd/' + str(owner), ['HalOtaOwner', 'watch', job, token])
        guard = helper('runtime-upgrade-guard.py', 'guardSha256')
        health = helper('ota-health-result.py', 'healthSha256')
        helper('ota-rollback.sh', 'rollbackSha256')
        if action == 'apply':
            apply(args)
        elif action == 'restart':
            restart()
        elif action == 'recover':
            recover()
        else:
            raise ValueError('unknown action')
    except Exception as error:
        message = str(error)[:512].encode()
        write(staging / ('ota_refusal_' + identity + ('-' + digest(message) if action == 'recover' else '')), message, action == 'recover')
        raise
