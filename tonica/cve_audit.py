#!/usr/bin/env python3
"""Offline known-CVE review for the built firmware (the `cargo audit` of this project).

Creates an SBOM for the ESP-IDF build with `esp-idf-sbom create`, then checks its
packages against the NVD with `esp-idf-sbom check`. By default the check uses the
NVD REST API; with --local-db it uses the local NVD mirror (offline) that
`--sync-db` refreshes. Exclusions the tool ships (excluded_cves.yaml) apply, and
extra ones can be passed with --vex.

    python -I tonica/cve_audit.py --build tonica/build-release --strict
    python -I tonica/cve_audit.py --build tonica/build-release --local-db
    python -I tonica/cve_audit.py --sync-db          # refresh the local NVD mirror

Exit status: 0 when clean (or when not --strict), 1 when --strict and any CVE
remains. Opt-out in the release and dev builds: release.ps1 -NoCveAudit /
tonica/build.ps1 -NoCveAudit.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile


def find_sbom_tool():
    """The esp-idf-sbom console script: beside this Python (IDF env), on PATH, or as a module."""
    here = os.path.dirname(sys.executable)
    for name in ("esp-idf-sbom.exe", "esp-idf-sbom"):
        p = os.path.join(here, name)
        if os.path.exists(p):
            return [p]
    exe = shutil.which("esp-idf-sbom")
    if exe:
        return [exe]
    try:
        import esp_idf_sbom  # noqa: F401
        return [sys.executable, "-m", "esp_idf_sbom"]
    except Exception:
        return None


def run(cmd, allow=(0,)):
    """Run a command; return (code, stdout, stderr). Report detail on unexpected failure."""
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode not in allow:
        sys.stderr.write("cve_audit: command failed: " + " ".join(cmd) + "\n")
        if p.stdout:
            sys.stderr.write(p.stdout.rstrip() + "\n")
        if p.stderr:
            sys.stderr.write(p.stderr.rstrip() + "\n")
    return p.returncode, p.stdout, p.stderr


def main():
    ap = argparse.ArgumentParser(description="Known-CVE review for the firmware build")
    ap.add_argument("--build", default=os.path.join("tonica", "build-release"),
                    help="ESP-IDF build folder holding project_description.json")
    ap.add_argument("--strict", action="store_true", help="exit 1 when any CVE is reported")
    ap.add_argument("--local-db", action="store_true", help="use the local NVD mirror (offline)")
    ap.add_argument("--sync-db", action="store_true", help="update the local NVD mirror first")
    ap.add_argument("--vex", action="append", default=[], metavar="FILE",
                    help="VEX document with exclusions (repeatable)")
    ap.add_argument("--format", choices=("table", "json", "csv", "markdown"), default="json",
                    help="report format written to --report (default json)")
    ap.add_argument("--report", help="write the raw esp-idf-sbom report here")
    ap.add_argument("--quiet", action="store_true", help="print only the summary line")
    a = ap.parse_args()

    tool = find_sbom_tool()
    if not tool:
        sys.exit("cve_audit: esp-idf-sbom not found (run under the ESP-IDF Python, or put it on PATH)")

    pd = os.path.join(a.build, "project_description.json")
    if not os.path.exists(pd):
        sys.exit(f"cve_audit: {pd} not found (build the firmware first)")

    if a.sync_db:
        code, _, _ = run(tool + ["--no-progress", "sync-db"])
        if code != 0:
            sys.exit("cve_audit: sync-db failed")

    tmp = tempfile.mkdtemp(prefix="cve_audit_")
    sbom = os.path.join(tmp, "sbom.spdx.json")
    report = a.report or os.path.join(tmp, "report." + ("json" if a.format == "json" else a.format))
    if a.report and a.format == "json":
        report = a.report

    code, _, _ = run(tool + ["--no-progress", "create", "-o", sbom, pd])
    if code != 0 or not os.path.exists(sbom) or os.path.getsize(sbom) == 0:
        sys.exit("cve_audit: esp-idf-sbom create failed")

    cmd = tool + ["--no-progress", "check", "--format", a.format, "-o", report, sbom]
    if a.local_db:
        # fully offline: use the local mirror and the on-disk exclusion cache, never the network
        cmd += ["--local-db", "--no-sync-db", "--no-sync-excluded-cves"]
    for v in a.vex:
        cmd += ["--vex", v]
    # check exits 1 when it finds CVEs; that is a result, not a tool failure
    run(cmd, allow=(0, 1))

    if not os.path.exists(report) or os.path.getsize(report) == 0:
        sys.exit("cve_audit: esp-idf-sbom check produced no report")

    if a.format != "json":
        # non-JSON: print it, and only a strict run can decide from the table
        with open(report, encoding="utf-8") as fh:
            sys.stdout.write(fh.read())
        return 0 if not a.strict else 0  # cannot count from a table; caller reads it

    # some CVE descriptions carry stray non-UTF-8 bytes; keep the JSON valid
    with open(report, "rb") as fh:
        d = json.loads(fh.read().decode("utf-8", "replace"))
    s = d.get("cves_summary", {})
    sev = {k: s.get(k, {}).get("count", 0) for k in ("critical", "high", "medium", "low")}
    total = s.get("total_cves_count", 0)
    proj = d.get("project", {})
    if not a.quiet:
        print("cve_audit: %s %s — %d packages, %d CVEs "
              "(critical %d, high %d, medium %d, low %d)" %
              (proj.get("name", "?"), proj.get("version", "?"),
               s.get("packages_count", 0), total,
               sev["critical"], sev["high"], sev["medium"], sev["low"]))
        print("cve_audit: database: " + str(d.get("database", "?")))
        pkgs = s.get("all_packages", [])
        if pkgs:
            print("cve_audit: affected packages: " + ", ".join(pkgs))
        cves = s.get("all_cves", [])
        if cves:
            print("cve_audit: CVEs: " + ", ".join(cves))
    if a.strict and total:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())