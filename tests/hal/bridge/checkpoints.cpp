#include "workflow.hpp"
#include <sys/wait.h>
#include <cstdlib>
#include <cstring>

namespace {
std::string fault;
bool hit = false;
int syncDirectory = -1;
std::string syncPath;
}

extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    if (!syncPath.empty()) {
        struct stat file{}, target{};
        if (!fstat(fd, &file) && !stat(syncPath.c_str(), &target) &&
            file.st_dev == target.st_dev && file.st_ino == target.st_ino) {
            hit = true;
            errno = EIO;
            return -1;
        }
    }
    if (fault == "complete_sync" && fd == syncDirectory) {
        hit = true;
        syncDirectory = -1;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

extern "C" int __real_linkat(int, const char*, int, const char*, int);
extern "C" int __real_unlinkat(int, const char*, int);
extern "C" int __real_renameat(int, const char*, int, const char*);

// 只在工作流可执行文件中拦截系统调用。退出点位于真实链接前或紧接成功链接之后。
extern "C" int __wrap_linkat(int from, const char* source, int to, const char* target, int flags) {
    using namespace workflow;
    const std::string name(target);
    if (fault == "before_discard" && name.find("discard-") == 0) _exit(75);
    if (name.find("healthy-") == 0 && fault == "commit_exit") {
        const auto pid = std::stoi(get("/run/pid-can-driver@bus.service"));
        require(pid > 1 && !kill(pid, SIGKILL), "首个进程未退出");
        for (int i = 0; i < 1000; ++i) {
            auto state = get("/proc/" + std::to_string(pid) + "/stat");
            if (state.empty() || state.find(") Z ") != std::string::npos) { hit = true; break; }
            usleep(1000);
        }
    }
    if (name.find("healthy-") == 0 && fault == "commit_revoke")
        hit = fs::remove("/run/gateway-station/ready-can-driver@bus.service");
    int result = __real_linkat(from, source, to, target, flags);
    // 旧内核不允许普通用户用空路径发布匿名文件。隔离测试仍用原文件描述符做真实硬链接。
    if (result && errno == ENOENT && flags == AT_EMPTY_PATH && from >= 0 && !*source) {
        const char* singleUser = std::getenv("HAL_TEST_SINGLE_UID");
        if (singleUser && !std::strcmp(singleUser, "1")) {
            const auto descriptor = "/proc/self/fd/" + std::to_string(from);
            result = __real_linkat(AT_FDCWD, descriptor.c_str(), to, target, AT_SYMLINK_FOLLOW);
        } else {
            errno = ENOENT;
        }
    }
    if (!result && name.find("completed-") == 0 && fault == "complete_sync") syncDirectory = to;
    if (!result && ((name.find("healthy-") == 0 && fault == "commit_stop") ||
                    (name.find("completed-") == 0 && fault == "complete_stop") ||
                    (name.find("accepted-") == 0 && fault == "boot_finish"))) _exit(73);
    if (!result && name.find("accepted-") == 0 && fault == "proof_readback") {
        std::ofstream(root / ("healthy-" + name.substr(9)), std::ios::app) << "bad=yes\n";
        hit = true;
    }
    return result;
}

extern "C" int __wrap_unlinkat(int dir, const char* name, int flags) {
    if (fault == "clear_retry" && std::string(name) == "hal-pending") {
        hit = true;
        errno = EIO;
        return -1;
    }
    const auto result = __real_unlinkat(dir, name, flags);
    // 下载目录也有同名原包，只在清理失败终态的工作副本时中断。
    if (!result && fault == "discard_stop" && !flags &&
        !access("/opt/modbus-gateway/ota/staging/ota_final_cleanstop.txt", F_OK) &&
        (std::string(name) == "payload" || std::string(name) == "manifest.json" || std::string(name) == "v2.tar.gz")) _exit(75);
    return result;
}

extern "C" int __wrap_renameat(int from, const char* source, int to, const char* target) {
    if (fault == "reserve_stop" && std::string(target) == "reservation") _exit(74);
    return __real_renameat(from, source, to, target);
}

namespace workflow {
void failSync(const fs::path& path, const std::function<void()>& call) {
    hit = false;
    syncPath = path.string();
    call();
    syncPath.clear();
    require(hit, "未命中同步失败点 " + path.string());
}

void stopDiscard(OtaService& service, const OtaRequest& job, bool before) {
    const auto child = fork();
    require(child >= 0, "无法创建清理进程");
    if (!child) {
        fault = before ? "before_discard" : "discard_stop";
        OtaReply reply;
        OtaStatus status;
        try { service.execute(job,job.machineCode,1,&reply,&status,{}); }
        catch (const std::exception&) { _exit(2); }
        _exit(1);
    }
    int status{};
    require(waitpid(child,&status,0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 75,
            "未在清理中途退出");
}

void interruptedReservation(const std::string& token) {
    const auto child = fork();
    require(child >= 0, "预约进程创建失败");
    if (!child) {
        fault = "reserve_stop";
        std::string path = "/opt/modbus-gateway/ota/downloads/archive";
        auto held = OtaHalBridge::reserveDownload(path,token,4096,0);
        _exit(1);
    }
    int status{};
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 74,
            "未命中预约发布中断点");
}

void bootSettle() {
    // 用空的运行卷模拟重新开机。只重新挂载测试用的命令目录。
    command("mkdir /opt/tools && mount --bind /run/tools /opt/tools && mount -t tmpfs -o mode=755 tmpfs /run && "
            "/opt/tools/mkdir /run/tools && /opt/tools/mount --bind /opt/tools /run/tools");
    auto unit = get("/opt/recover.service");
    auto pos = unit.find("ExecStart=") + 10;
    command(unit.substr(pos, unit.find('\n',pos)-pos));
}

void checkpoint(const std::string& name, OtaService& service, const std::string& token) {
    const auto id = records::key("job2",token);
    const auto receipt = root / ("accepted-" + id), done = root / ("completed-" + id);
    const auto pending = root / "hal-pending", final = staging / "ota_final_job2.txt";
    const auto original = get(pending), restarts = get("/run/restarts"), applied = get(staging / "applied_jobs.txt");
    const std::string owner = "/opt/modbus-gateway/bin/HalOtaOwner ";
    if (name == "owner_limit") {
        for (int i = 0; i < 4120; ++i) put(staging / ("extra" + std::to_string(i)), "1");
        const auto dir = fs::path("/opt/modbus-gateway/ota/downloads") / ("transaction-" + token);
        fs::create_directory(dir);
        put(dir / "reservation", "short");
        command("timeout 30 " + owner + "watch job2 " + token);
        require(service.loadFinalStatusesReadOnly().truncated && fs::exists(final) && fs::exists(done) &&
                get(dir.parent_path() / ("quarantine-" + dir.filename().string()) / "reservation") == "short",
                "损坏预约或目录截断阻断独立看护");
        return;
    }
    if (name == "lost_complete" || name == "machine_code") {
        command("timeout 30 " + owner + "watch job2 " + token);
        const auto completion = get(done), success = get(final);
        require(!completion.empty() && success.find("status=completed") != std::string::npos &&
                !fs::exists(pending) && get("/run/restarts") == restarts, "独立看护未完成");
        if (name == "machine_code") machineView(service,token);
        else {
            fs::remove(done);
            // 已有终态不能代替原租约、晋升证据或指针。
            const auto promoted = root / ("promoted-" + id);
            File writer(open((staging / "ota_job_job2.lock").c_str(), O_RDWR));
            require(writer && !flock(writer.number, LOCK_EX | LOCK_NB), "无法持有原租约");
            command(owner + "settle; test $? = 1");
            require(!fs::exists(done), "占锁时补写完成记录");
            writer = File();
            for (auto file : {promoted, receipt, root / "confirmed.conf", staging / "ota_active_job.txt", final}) {
                const auto saved = get(file);
                put(file,"wrong\n");
                service.reconcilePendingJobs();
                require(!fs::exists(done), "错误身份或凭据仍补齐完成记录");
                put(file,saved);
            }
        }
        bootSettle();
        require(get(done) == completion && get(final) == success && !fs::exists(pending), "开机未恢复完成记录");
        if (name == "lost_complete") {
            fs::remove(done);
            service.reconcilePendingJobs();
            require(get(done) == completion, "自动重入未补齐");
            fs::remove(done);
        }
        command(owner + "settle && " + owner + "settle");
        require(get(done) == completion && get(final) == success && get(staging / "applied_jobs.txt") == applied &&
                !fs::exists("/run/restarts") && !fs::exists("/run/launch"), "重复核账改变了事务或执行次数");
        return;
    }
    fault = name == "old_settle" ? "boot_finish" : name;
    if (name == "commit_stop" || name == "complete_stop" || fault == "boot_finish") {
        const auto child = fork();
        require(child >= 0, "无法创建中断进程");
        if (!child) { service.reconcilePendingJobs(); _exit(1); }
        int status{};
        require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 73,
                "未命中发布中断点");
    } else {
        service.reconcilePendingJobs();
        require(hit, "未命中提交检查点");
    }
    fault.clear();
    require(!fs::exists(final) && fs::exists(root / ("healthy-" + id)), "提前发布终态或未到暂存点");
    if (name.find("commit_") == 0 || name == "proof_readback") {
        if (name != "proof_readback") require(!fs::exists(receipt), "无效见证仍提交了回执");
        service.reconcilePendingJobs();
        command(owner + "settle; test $? = 1");
        require(!fs::exists(done) && !fs::exists(final) && service.installedVersion() == "v1" &&
                get(pending) == original && service.loadFinalStatuses().empty(), "重入错误晋升");
        return;
    }
    const bool linked = name == "complete_stop" || name == "complete_sync";
    require(fs::exists(receipt) && fs::exists(done) == linked &&
            fs::exists(pending) == !linked, "启动限制与完成时序不符");
    if (name == "old_settle") {
        // 按旧版格式构造已签收、尚未晋升的原始证据。新签名和下载入口不接收这个机器码。
        auto replace = [](std::string bytes, const std::string& from, const std::string& to) {
            return bytes.replace(bytes.find(from),from.size(),to);
        };
        const auto approval = etc / "approval-job2.conf", intent = staging / "ota_job_job2.json";
        const auto frozen = root / ("prepared-" + id), proof = root / ("healthy-" + id);
        const auto oldApproval = get(approval), oldFrozen = get(frozen), oldProof = get(proof);
        const auto newApproval = replace(oldApproval,"machine=GW\n","machine=GW/01\n");
        const auto newFrozen = replace(replace(oldFrozen,oldApproval,newApproval),sha256Hex(oldApproval),sha256Hex(newApproval));
        const auto hash = sha256Hex(newFrozen);
        const auto newProof = replace(replace(oldProof,"machine=GW\n","machine=GW/01\n"),sha256Hex(oldFrozen),hash);
        const auto originalIntent = get(intent);
        put(approval,newApproval);
        put(frozen,newFrozen);
        for (auto prefix : {"consumed-", "executing-"}) put(root / (prefix + id),hash + "\n");
        put(pending,replace(original,sha256Hex(oldFrozen),hash));
        put(proof,newProof);
        put(receipt,replace(get(receipt),sha256Hex(oldProof),sha256Hex(newProof)));
        command(owner + "settle; test $? = 1");
        require(!fs::exists(done) && !fs::exists(final), "错机器意图冒认旧回执");
        put(intent,replace(originalIntent,"\"GW\"","\"GW/01\""));
        put(approval,oldApproval);
        command(owner + "settle; test $? = 1");
        require(!fs::exists(done) && !fs::exists(final), "错机器审批冒认旧回执");
        put(approval,newApproval);
        bootSettle();
        const auto marker = get(final), pointer = get(root / "confirmed.conf");
        OtaStatus item;
        require(service.readFinal("job2","GW/01",token,item) && item.stage == "completed" &&
                !service.readFinal("job2","GW",token,item) && service.installedVersion() == "v2" &&
                get(done) == sha256Hex(newProof) + "\n" && !fs::exists(pending), "旧机器码未按原身份收尾");
        command(owner + "settle && " + owner + "settle");
        require(get(final) == marker && get(root / "confirmed.conf") == pointer &&
                get(staging / "applied_jobs.txt") == applied && !fs::exists("/run/restarts") &&
                !fs::exists("/run/launch"), "旧机器码重复收尾改变了终态或安装记录");
        return;
    }
    if (name == "boot_finish") {
        bootSettle();
    } else service.reconcilePendingJobs();
    require(fs::exists(done) && !fs::exists(pending) && get(final).find("status=completed") != std::string::npos,
            "重入未完成收尾");
    put(pending,original);
    require(service.loadFinalStatuses().empty(), "有未决限制时暴露了历史成功");
    command(owner + "settle && " + owner + "settle");
    const auto other = "transaction=" + std::string(64,'b') + "\nfrozen=" + std::string(64,'c') + "\n";
    put(pending,other);
    const auto marker = get(staging / "current_version.txt");
    command(owner + "settle; test $? = 1");
    require(get(pending) == other && get(staging / "current_version.txt") == marker, "错误清理其他任务");
    fs::remove(pending);
    require(service.installedVersion() == "v2" && get(staging / "applied_version.txt") == "v2\n" &&
            get(staging / "current_version.txt").find("currentVersion=v2\n") != std::string::npos &&
            get(staging / "applied_jobs.txt") == applied && get("/run/restarts") ==
                (name == "boot_finish" ? "" : restarts), "收尾改变安装次数、重启次数或版本");
}
}
