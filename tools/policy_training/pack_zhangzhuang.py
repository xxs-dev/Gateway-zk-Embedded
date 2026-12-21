"""生成张庄训练包和配套 Colab 入口。归档只收固定的脱敏切片、报告和训练源码。"""

import argparse
import hashlib
import json
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

import zhangzhuang as station

HERE = Path(__file__).resolve().parent
CSV = "history_14d_60s.csv"
ARCHIVE = "zhangzhuang_01_14d.zip"
SCRIPTS = ("teacher_solver.py", "zhangzhuang.py", "train_multi_policy_colab.py", "export_ebdt.py")


def pack(folder):
    profile = json.loads((folder / "site_profile.json").read_bytes())
    if profile.get("teacher") != "zhangzhuang_01":
        raise ValueError("仅支持张庄清洗目录")
    station.read_context(folder / CSV, profile)
    paths = [folder / name for name in (CSV, station.CONTEXT, "site_profile.json", "etl_report.json")]
    paths.extend(HERE / name for name in SCRIPTS)
    archive = folder / ARCHIVE
    with ZipFile(archive, "x") as output:
        for path in paths:
            # 固定时间和换行，避免同一份源码因 Windows 检出设置产生不同内容。
            data = path.read_bytes()
            if path.suffix == ".py":
                data = data.replace(b"\r\n", b"\n")
            output.writestr(ZipInfo(path.name), data, compress_type=ZIP_DEFLATED, compresslevel=9)
    with ZipFile(archive) as output:
        if output.testzip() is not None:
            raise ValueError("训练包回读失败")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    notebook = json.loads((HERE / "colab_a100_multi_policy_training.ipynb").read_bytes())
    notebook["cells"][0]["source"] = [
        "# 张庄农网光伏离线训练\n",
        "SOC 10%–98% 全区间调压、三相平衡和光伏消纳。增强只用于训练，低、中、高电量专项分别报告。\n",
        f"选择 GPU，把配套的 `{ARCHIVE}` 上传到 Colab 左侧文件栏的 `/content/`。运行下方单元并授权挂载 Drive。\n",
        "产物写入 MyDrive/gateway-zk-models/release2_multi_policy/，只取含 _READY 的目录。单元结束自动释放运行时。"
    ]
    # 复用现有 GPU 检查、持久化、卸载与释放逻辑。先校验整个归档再导入脚本。
    template = notebook["cells"][1]["source"]
    start = next(i for i, line in enumerate(template) if line.startswith("source = "))
    end = template.index("try:\n", start)
    setup = [
        "import hashlib, tempfile, zipfile\n",
        f"archive = Path('/content/{ARCHIVE}')\n",
        "source = Path(tempfile.mkdtemp(dir='/content'))\n",
        "output = Path('/content/drive/MyDrive/gateway-zk-models/release2_multi_policy')\n",
        f"options = ['--output', str(output), '--csv', str(source / '{CSV}'),\n",
        "           '--site-profile', str(source / 'site_profile.json'), '--augment-zhangzhuang']\n",
        "try:\n",
        f"    if hashlib.sha256(archive.read_bytes()).hexdigest() != '{digest}':\n",
        "        raise ValueError('上传的训练包与本笔记本不匹配')\n",
        "    with zipfile.ZipFile(archive) as package:\n",
        "        package.extractall(source)\n",
    ]
    notebook["cells"][1]["source"] = template[:start] + setup + template[end + 1:]
    compile("".join(notebook["cells"][1]["source"]), "<colab>", "exec")
    path = folder / "train_zhangzhuang.ipynb"
    path.write_text(json.dumps(notebook, ensure_ascii=False, indent=2), encoding="utf-8")
    print(archive, archive.stat().st_size, digest)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    pack(parser.parse_args().folder)
