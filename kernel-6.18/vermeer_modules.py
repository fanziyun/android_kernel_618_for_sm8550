"""Check the Vermeer SoC build inputs and both boot load lists."""
import os
from pathlib import Path
import re
import sys


def require(condition, message):
    if not condition:
        raise SystemExit(f"Vermeer: {message}. Check BUILD_ROOT and ROM inputs or use --rebuild.")


def soc_modules(root, release):
    expected = re.findall(r"^obj-m\s*\+=\s*(\S+\.o)$", (root / "Kbuild").read_text(), re.M)
    order = (root / "modules.order").read_text().splitlines()
    require(order and sorted(order) == sorted(expected), "modules.order disagrees with Kbuild")
    modules = []
    for obj in order:
        require(re.fullmatch(r"[\w.-]+\.o", obj), f"unexpected SoC object {obj}")
        module = root / (obj[:-2] + ".ko")
        require(module.is_file(), f"missing {module}")
        require(b"vermagic=" + release.encode() + b" " in module.read_bytes(), f"wrong release in {module}")
        modules.append(module)
    print(*modules, sep="\n")


def check_stage(root):
    first = (root / "modules.load").read_text().splitlines()
    batch = (root / "k618_batch.load").read_text().splitlines()
    print(f"Vermeer: modules.load={len(first)}, k618_batch.load={len(batch)}")
    require(len(set(first + batch)) == len(first) + len(batch), "duplicate load entries")
    for name in first + batch:
        require(name.endswith(".ko") and (root / name).is_file() and (root / name).stat().st_size,
                f"missing or empty module {name}")
    dependencies = {}
    for line in (root / "modules.dep").read_text().splitlines():
        module, _, providers = line.partition(":")
        dependencies[Path(module).name] = {Path(path).name for path in providers.split()}
    pending = list(first)
    early = set(first)
    while pending:
        for provider in dependencies.get(pending.pop(), set()) - early:
            require((root / provider).is_file(), f"missing first-stage dependency {provider}")
            early.add(provider)
            pending.append(provider)
    audio = Path(__file__).with_name("k618_vermeer_audio.load").read_text().splitlines()
    required_audio = {name for name in audio if name.endswith(".ko")}
    required = {"msm_drm.ko", "msm_kgsl.ko", "kiwi_v2.ko", "tipc.ko", "minet618.ko"}
    required.update(required_audio - early)
    for option, name in [("VERMEER_WALT_MODULE", "sched-walt.ko"),
                         ("VERMEER_MILLET_MODULE", "millet_core.ko"),
                         ("IORAP2_MODULE", "iorap2.ko")]:
        if os.environ.get(option):
            required.add(name)
    if os.environ.get("VERMEER_TOUCH_DIR"):
        required.update(["goodix_core.ko", "xiaomi_touch.ko"])
    required_first = {"k618_load.ko", "k618_probe.ko", "k618_panicsig.ko"}
    for label, actual, extra in [("modules.load", first, required_first),
                                 ("k618_batch.load", batch, required)]:
        baseline = Path(__file__).with_name("vermeer-" + label)
        missing = (set(baseline.read_text().split()) | extra) - set(actual)
        require(not missing, f"{label} missing {len(missing)} modules: {sorted(missing)[:10]}")


if __name__ == "__main__":
    if sys.argv[1] == "soc":
        soc_modules(Path(sys.argv[2]), sys.argv[3])
    elif sys.argv[1] == "stage":
        check_stage(Path(sys.argv[2]))
    else:
        raise SystemExit("Expected soc <directory> <release> or stage <directory>")
