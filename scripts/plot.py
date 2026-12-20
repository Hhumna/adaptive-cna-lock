#!/usr/bin/env python3
"""Generate throughput, p99 wait latency, and Jain's fairness plots from sweep CSV."""

import argparse
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd

CS_LABELS = {
    50: "short",
    500: "medium",
    5000: "long",
}

LOCK_ORDER = ["pthread", "tas", "ticket", "mcs", "cna", "adaptive_cna"]
LOCK_STYLE = {
    "pthread":      {"color": "#4c78a8", "marker": "o"},
    "tas":          {"color": "#e45756", "marker": "s"},
    "ticket":       {"color": "#f58518", "marker": "^"},
    "mcs":          {"color": "#54a24b", "marker": "D"},
    "cna":          {"color": "#b279a2", "marker": "v"},
    "adaptive_cna": {"color": "#72b7b2", "marker": "P"},
}


def cs_label(cs_ns: int) -> str:
    return CS_LABELS.get(int(cs_ns), f"cs_{int(cs_ns)}ns")


def ordered_locks(present) -> list[str]:
    present_set = set(present)
    ordered = [l for l in LOCK_ORDER if l in present_set]
    extras = sorted(present_set - set(ordered))
    return ordered + extras


def plot_metric(df_cs: pd.DataFrame,
                metric: str,
                ylabel: str,
                title: str,
                out_path: Path,
                scale_y: float = 1.0,
                log_y: bool = False,
                y_bounds: tuple[float, float] | None = None,
                ref_cpus: int | None = None) -> None:
    grouped = (
        df_cs.groupby(["lock", "threads"])[metric]
        .agg(["mean", "std"])
        .reset_index()
    )
    grouped["mean"] = grouped["mean"] * scale_y
    grouped["std"] = grouped["std"].fillna(0.0) * scale_y

    threads_sorted = sorted(grouped["threads"].unique())
    locks = ordered_locks(grouped["lock"].unique())

    fig, ax = plt.subplots(figsize=(8, 5))

    for lock in locks:
        sub = grouped[grouped["lock"] == lock].sort_values("threads")
        style = LOCK_STYLE.get(lock, {"marker": "o"})
        ax.errorbar(
            sub["threads"],
            sub["mean"],
            yerr=sub["std"],
            label=lock,
            marker=style.get("marker", "o"),
            color=style.get("color"),
            linewidth=2.0,
            markersize=6,
            capsize=3,
        )

    ax.set_xscale("log", base=2)
    ax.set_xticks(threads_sorted)
    ax.set_xticklabels([str(t) for t in threads_sorted])
    ax.set_xlabel("Threads")
    ax.set_ylabel(ylabel)
    ax.set_title(title)

    if log_y:
        ax.set_yscale("log")
    if y_bounds is not None:
        ax.set_ylim(*y_bounds)
    if ref_cpus is not None and min(threads_sorted) < ref_cpus < max(threads_sorted):
        ax.axvline(ref_cpus, color="#888888", linestyle="--", linewidth=1.0, alpha=0.7)
        ax.text(ref_cpus * 1.03, ax.get_ylim()[0], f"{ref_cpus} CPUs",
                fontsize=8, color="#666666", va="bottom")

    ax.grid(True, which="both", linestyle=":", alpha=0.5)
    ax.legend(frameon=True)
    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def main() -> None:
    parser = argparse.ArgumentParser(description="Plot lock benchmark CSV results.")
    parser.add_argument("--csv", default="results/sweep.csv", help="Input CSV path")
    parser.add_argument("--outdir", default="results", help="Output directory for PNGs")
    parser.add_argument("--cpus", type=int, default=12, help="Logical CPU count for reference line (0 to hide)")
    args = parser.parse_args()

    csv_path = Path(args.csv)
    outdir = Path(args.outdir)
    outdir.mkdir(parents=True, exist_ok=True)

    df = pd.read_csv(csv_path)
    if df.empty:
        raise SystemExit(f"CSV file is empty: {csv_path}")

    ref_cpus = args.cpus if args.cpus > 0 else None
    saved: list[Path] = []

    for cs_ns in sorted(df["cs_ns"].unique()):
        df_cs = df[df["cs_ns"] == cs_ns]
        label = cs_label(cs_ns)

        p_thr = outdir / f"throughput_vs_threads_{label}.png"
        plot_metric(
            df_cs,
            metric="throughput_ops_s",
            ylabel="Throughput (Mops/s)",
            title=f"Throughput vs Threads — CS={label} ({int(cs_ns)} ns)",
            out_path=p_thr,
            scale_y=1e-6,
            log_y=False,
            ref_cpus=ref_cpus,
        )
        saved.append(p_thr)

        p_p99 = outdir / f"p99_wait_vs_threads_{label}.png"
        plot_metric(
            df_cs,
            metric="p99_wait_ns",
            ylabel="p99 Wait Latency (ns, log scale)",
            title=f"p99 Wait Latency vs Threads — CS={label} ({int(cs_ns)} ns)",
            out_path=p_p99,
            scale_y=1.0,
            log_y=True,
            ref_cpus=ref_cpus,
        )
        saved.append(p_p99)

        jfi_min = float(df_cs["jains_fairness"].min())
        y_lo = max(0.0, min(0.95, jfi_min - 0.05))
        p_jfi = outdir / f"fairness_vs_threads_{label}.png"
        plot_metric(
            df_cs,
            metric="jains_fairness",
            ylabel="Jain's Fairness Index",
            title=f"Fairness vs Threads — CS={label} ({int(cs_ns)} ns)",
            out_path=p_jfi,
            scale_y=1.0,
            log_y=False,
            y_bounds=(y_lo, 1.02),
            ref_cpus=ref_cpus,
        )
        saved.append(p_jfi)

    print(f"Generated {len(saved)} plots in {outdir}:")
    for p in saved:
        print(f"  {p}")


if __name__ == "__main__":
    main()
