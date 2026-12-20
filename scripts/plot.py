#!/usr/bin/env python3
"""Generate benchmark comparison plots and AdaptiveCNA ablation bar charts."""

import argparse
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

CS_LABELS = {
    50: "short",
    500: "medium",
    5000: "long",
}

LOCK_ORDER = ["pthread", "tas", "ticket", "mcs", "cna", "adaptive_cna"]
LOCK_STYLE = {
    "pthread":         {"color": "#4c78a8", "marker": "o"},
    "tas":             {"color": "#e45756", "marker": "s"},
    "ticket":          {"color": "#f58518", "marker": "^"},
    "mcs":             {"color": "#54a24b", "marker": "D"},
    "cna":             {"color": "#b279a2", "marker": "v"},
    "adaptive_cna":    {"color": "#17becf", "marker": "P"},
    "acna_no_lowpath": {"color": "#9467bd", "marker": "X"},
    "acna_no_batch":   {"color": "#ff9da7", "marker": "<"},
    "acna_no_starve":  {"color": "#8c564b", "marker": ">"},
}

ABLATION_ORDER = ["cna", "adaptive_cna", "acna_no_lowpath", "acna_no_batch", "acna_no_starve"]
ABLATION_DISPLAY = {
    "cna":             "CNA\n(baseline)",
    "adaptive_cna":    "AdaptiveCNA\n(full)",
    "acna_no_lowpath": "No\nLowPath",
    "acna_no_batch":   "No\nAdaptBatch",
    "acna_no_starve":  "No\nStarveGuard",
}


def cs_label(cs_ns: int) -> str:
    return CS_LABELS.get(int(cs_ns), f"cs_{int(cs_ns)}ns")


def ordered_locks(present) -> list[str]:
    present_set = set(present)
    ordered = [l for l in LOCK_ORDER if l in present_set]
    extras = sorted(present_set - set(ordered))
    return ordered + extras


def safe_yerr(means: np.ndarray, stds: np.ndarray, log_y: bool):
    if not log_y:
        return stds
    # Clamp lower error bars on log axes so they never cross zero or shoot off-chart.
    err_lo = np.minimum(stds, means * 0.5)
    err_hi = stds
    return np.vstack([err_lo, err_hi])


def plot_metric(ax,
                df_cs: pd.DataFrame,
                metric: str,
                ylabel: str,
                title: str,
                scale_y: float = 1.0,
                log_y: bool = False,
                y_bounds: tuple[float, float] | None = None,
                ref_cpus: int | None = None,
                locks_subset: list[str] | None = None) -> None:
    if locks_subset is not None:
        df_cs = df_cs[df_cs["lock"].isin(locks_subset)]
    if df_cs.empty:
        return

    grouped = (
        df_cs.groupby(["lock", "threads"])[metric]
        .agg(["mean", "std"])
        .reset_index()
    )
    grouped["mean"] = grouped["mean"] * scale_y
    grouped["std"] = grouped["std"].fillna(0.0) * scale_y

    threads_sorted = sorted(grouped["threads"].unique())
    locks = ordered_locks(grouped["lock"].unique())

    for lock in locks:
        sub = grouped[grouped["lock"] == lock].sort_values("threads")
        style = LOCK_STYLE.get(lock, {"marker": "o"})
        means = sub["mean"].to_numpy()
        stds = sub["std"].to_numpy()
        ax.errorbar(
            sub["threads"],
            means,
            yerr=safe_yerr(means, stds, log_y),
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
    ax.legend(frameon=True, fontsize=8)


def save_single_plot(df_cs: pd.DataFrame, out_path: Path, **kwargs) -> None:
    fig, ax = plt.subplots(figsize=(8, 5))
    plot_metric(ax, df_cs, **kwargs)
    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def save_focus_panel(df_cs: pd.DataFrame, cs_ns: int, out_path: Path, ref_cpus: int | None) -> None:
    """Side-by-side comparison: AdaptiveCNA vs CNA vs MCS."""
    focus = ["mcs", "cna", "adaptive_cna"]
    label = cs_label(cs_ns)
    fig, axes = plt.subplots(1, 3, figsize=(16, 4.8))

    plot_metric(
        axes[0], df_cs,
        metric="throughput_ops_s",
        ylabel="Throughput (Mops/s)",
        title=f"Throughput ({label}, {int(cs_ns)} ns)",
        scale_y=1e-6, log_y=False, ref_cpus=ref_cpus, locks_subset=focus,
    )
    plot_metric(
        axes[1], df_cs,
        metric="p99_wait_ns",
        ylabel="p99 Wait (ns, log)",
        title=f"p99 Wait ({label}, {int(cs_ns)} ns)",
        scale_y=1.0, log_y=True, ref_cpus=ref_cpus, locks_subset=focus,
    )
    sub_f = df_cs[df_cs["lock"].isin(focus)]
    jfi_min = float(sub_f["jains_fairness"].min()) if not sub_f.empty else 0.7
    y_lo = max(0.0, min(0.95, jfi_min - 0.05))
    plot_metric(
        axes[2], df_cs,
        metric="jains_fairness",
        ylabel="Jain's Fairness Index",
        title=f"Fairness ({label}, {int(cs_ns)} ns)",
        scale_y=1.0, log_y=False, y_bounds=(y_lo, 1.02),
        ref_cpus=ref_cpus, locks_subset=focus,
    )

    fig.suptitle(f"AdaptiveCNA vs CNA vs MCS — CS={label} ({int(cs_ns)} ns)", fontsize=13)
    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def save_ablation_chart(df_abl: pd.DataFrame, target_threads: int, out_path: Path) -> None:
    """Grouped bar chart of AdaptiveCNA ablation variants at target_threads."""
    sub = df_abl[df_abl["threads"] == target_threads]
    if sub.empty:
        return

    cs_vals = sorted(sub["cs_ns"].unique())
    variants = [v for v in ABLATION_ORDER if v in set(sub["lock"].unique())]
    if not variants:
        return

    metrics = [
        ("throughput_ops_s", "Throughput (Mops/s)", 1e-6, False),
        ("p99_wait_ns",      "p99 Wait (µs, log)",  1e-3, True),
        ("jains_fairness",   "Jain's Fairness Index", 1.0, False),
    ]

    fig, axes = plt.subplots(1, 3, figsize=(16.5, 5.2))
    x = np.arange(len(cs_vals))
    width = 0.8 / len(variants)

    for ax, (col, ylabel, scale, log_y) in zip(axes, metrics):
        for i, v in enumerate(variants):
            means, stds = [], []
            for cs_ns in cs_vals:
                vals = sub[(sub["cs_ns"] == cs_ns) & (sub["lock"] == v)][col] * scale
                means.append(float(vals.mean()) if not vals.empty else 0.0)
                stds.append(float(vals.std()) if len(vals) > 1 else 0.0)
            offset = (i - (len(variants) - 1) / 2.0) * width
            color = LOCK_STYLE.get(v, {}).get("color")
            yerr = safe_yerr(np.array(means), np.array(stds), log_y)
            ax.bar(
                x + offset, means, width=width * 0.92,
                yerr=yerr, capsize=3,
                label=ABLATION_DISPLAY.get(v, v).replace("\n", " "),
                color=color, edgecolor="#333333", linewidth=0.5,
            )

        ax.set_xticks(x)
        ax.set_xticklabels([f"{cs_label(c)}\n({int(c)} ns)" for c in cs_vals])
        ax.set_ylabel(ylabel)
        ax.set_title(ylabel)
        if col == "jains_fairness":
            jfi_min = float(sub[col].min())
            ax.set_ylim(max(0.0, min(0.7, jfi_min - 0.05)), 1.03)
        if log_y:
            ax.set_yscale("log")
        ax.grid(True, axis="y", linestyle=":", alpha=0.5)

    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, loc="upper center", ncol=len(variants),
               bbox_to_anchor=(0.5, 0.94), frameon=True, fontsize=9)
    fig.suptitle(f"AdaptiveCNA Ablation Study — N={target_threads} Threads (Imbalanced 6 vs 2 Sockets)",
                 fontsize=13, y=0.99)
    fig.tight_layout(rect=[0, 0, 1, 0.87])
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def main() -> None:
    parser = argparse.ArgumentParser(description="Plot lock benchmark CSV results.")
    parser.add_argument("--csv", default="results/sweep.csv", help="Main sweep CSV path")
    parser.add_argument("--ablation-csv", default="results/ablation.csv", help="Ablation CSV path")
    parser.add_argument("--ablation-threads", type=int, default=8, help="Thread count for ablation bar chart")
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
        save_single_plot(
            df_cs, p_thr,
            metric="throughput_ops_s",
            ylabel="Throughput (Mops/s)",
            title=f"Throughput vs Threads — CS={label} ({int(cs_ns)} ns)",
            scale_y=1e-6, log_y=False, ref_cpus=ref_cpus,
        )
        saved.append(p_thr)

        p_p99 = outdir / f"p99_wait_vs_threads_{label}.png"
        save_single_plot(
            df_cs, p_p99,
            metric="p99_wait_ns",
            ylabel="p99 Wait Latency (ns, log scale)",
            title=f"p99 Wait Latency vs Threads — CS={label} ({int(cs_ns)} ns)",
            scale_y=1.0, log_y=True, ref_cpus=ref_cpus,
        )
        saved.append(p_p99)

        jfi_min = float(df_cs["jains_fairness"].min())
        y_lo = max(0.0, min(0.95, jfi_min - 0.05))
        p_jfi = outdir / f"fairness_vs_threads_{label}.png"
        save_single_plot(
            df_cs, p_jfi,
            metric="jains_fairness",
            ylabel="Jain's Fairness Index",
            title=f"Fairness vs Threads — CS={label} ({int(cs_ns)} ns)",
            scale_y=1.0, log_y=False, y_bounds=(y_lo, 1.02), ref_cpus=ref_cpus,
        )
        saved.append(p_jfi)

        p_cmp = outdir / f"compare_acna_cna_mcs_{label}.png"
        save_focus_panel(df_cs, cs_ns, p_cmp, ref_cpus)
        saved.append(p_cmp)

    abl_path = Path(args.ablation_csv)
    if abl_path.exists():
        df_abl = pd.read_csv(abl_path)
        if not df_abl.empty:
            p_abl = outdir / f"ablation_bar_N{args.ablation_threads}.png"
            save_ablation_chart(df_abl, args.ablation_threads, p_abl)
            if p_abl.exists():
                saved.append(p_abl)

    print(f"Generated {len(saved)} plots in {outdir}:")
    for p in saved:
        print(f"  {p}")


if __name__ == "__main__":
    main()
