#!/usr/bin/env python3

from pathlib import Path


ROOT = Path(__file__).resolve().parent
CORPUS = ROOT / "corpus"


def write_case(name: str, *, func_id: int, seed: int, flags: int = 0, repeat: int = 1, case_id: int) -> None:
    path = CORPUS / name
    path.write_text(
        "\n".join(
            [
                "enabled=1",
                f"func_id={func_id}",
                f"seed=0x{seed:x}",
                f"flags=0x{flags:x}",
                f"repeat={repeat}",
                f"case_id={case_id}",
                "",
            ]
        ),
        encoding="ascii",
    )
    print(f"wrote {path}")


def main() -> None:
    CORPUS.mkdir(parents=True, exist_ok=True)

    write_case("00-get-msr.case", func_id=15, seed=0x1001, case_id=1)
    write_case("01-set-cr0.case", func_id=23, seed=0x2001, case_id=2)
    write_case("02-set-segment.case", func_id=19, seed=0x3001, case_id=3)
    write_case("03-vcpu-run.case", func_id=43, seed=0x4001, case_id=4)
    write_case("04-load-mmu-pgd.case", func_id=74, seed=0x5001, case_id=5)
    write_case("05-random-func.case", func_id=0, seed=0x6001, flags=0x1, case_id=6)


if __name__ == "__main__":
    main()
