"""Is our PDFium branch one Google still fixes? The decision behind release-readiness 9c.

The standing rule (CLAUDE.md, Dave, 2026-12-15, #875): our PDFium is the branch of a Chrome
milestone Google serves on Stable or Extended Stable, built from that branch's newest commit.
The exception (Dave, 2026-12-27, #884): a branch we are already on may be ahead of Stable while
its milestone is in `beta` or `stable_cut`. Google moved desktop Stable back from M160 to M159 in
December 2026 and 9c called our M160 branch "not supported", which it was not.

A pure function over chromiumdash's data, so every case is tested with canned JSON
(tools/test_pdfium_currency.py) rather than only on whatever day Google's data shows it.
"""

AHEAD_PHASES = ("beta", "stable_cut")


def assess(ours, served, milestones):
    """Our branch against Chrome's release data.

    ours        our PDFium branch number, as a string ("8195")
    served      {"Stable": (milestone, version), "Extended": (milestone, version)} for Windows
    milestones  the rows of chromiumdash's fetch_milestones

    Returns (status, line, check_head): status is "OK" or "ATTENTION"; check_head says whether
    the newest-commit check should run next (it should whenever the branch itself is fine).
    """
    branch_of = {int(m["milestone"]): str(m["pdfium_branch"])
                 for m in milestones if m.get("pdfium_branch")}
    supported = {}
    for channel, (milestone, version) in served.items():
        if branch_of.get(milestone):
            supported.setdefault(branch_of[milestone], []).append(f"{channel} M{milestone} ({version})")
    supported = {b: " and ".join(w) for b, w in supported.items()}
    want = ", ".join(f"chromium/{b} = {w}" for b, w in sorted(supported.items()))

    if ours in supported:
        return "OK", f"PDFium chromium/{ours} is {supported[ours]}", True

    rows = [m for m in milestones if str(m.get("pdfium_branch") or "") == ours]
    if not rows:
        return ("ATTENTION", f"PDFium chromium/{ours} is not a supported Chrome milestone branch, "
                f"so it gets no security fixes; supported: {want}", False)
    row = rows[0]
    milestone = int(row["milestone"])
    if "schedule_phase" not in row:
        return ("ATTENTION", f"could not read the phase of M{milestone} (chromium/{ours}) from "
                f"chromiumdash; PDFium currency not decided", False)
    phase = row["schedule_phase"]
    stable = served.get("Stable")
    if phase in AHEAD_PHASES and stable and milestone > stable[0]:
        stable_branch = branch_of.get(stable[0])
        at = f" (chromium/{stable_branch})" if stable_branch else ""
        return ("OK", f"PDFium chromium/{ours} is M{milestone} ({phase}), ahead of Stable "
                f"M{stable[0]}{at}: allowed for a branch we are already on (#884)", True)
    return ("ATTENTION", f"PDFium chromium/{ours} is M{milestone} ({phase or 'no phase'}) and Google "
            f"no longer serves it, so it gets no security fixes; supported: {want}", False)
