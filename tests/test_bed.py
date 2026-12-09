"""The bed is what we think it is, and what it exposes is what the
documentation, the alert rules and the dashboard say.

    EXPECT_VERSION   the release under test (verify.sh passes VERSION): every
                     daemon and every server must report it - a bed left
                     running on an older image would pass everything else.
"""

import os
import re
import urllib.request

import pytest

from conftest import ALL_DAEMONS, NS, daemon_stats

EXPECT_VERSION = os.environ.get("EXPECT_VERSION", "")
REPO = "/repo"
PREFIX = "aerospike_ce_xdr_"
READMES = ("README.md", "README.ko.md")   # English, Korean - kept in step (verify.sh static)


def _info(client, cmd):
    out = {}
    for node, (err, resp) in client.info_all(cmd).items():
        assert err is None, (node, err)
        out[node] = resp.strip()
    return out


@pytest.mark.skipif(not EXPECT_VERSION, reason="EXPECT_VERSION not set (verify.sh sets it)")
def test_bed_runs_the_version_under_test(c1, c2):
    for h in ALL_DAEMONS:
        assert daemon_stats(h)["version"] == EXPECT_VERSION, h
    for c in (c1, c2):
        for node, build in _info(c, "build").items():
            assert build == EXPECT_VERSION.split("-")[0], (node, build)


def test_xdr_namespaces_resolve_conflicts_by_last_update_time(c1, c2):
    for c in (c1, c2):
        for node, cfg in _info(c, f"get-config:context=namespace;id={NS}").items():
            kv = dict(x.partition("=")[::2] for x in cfg.split(";"))
            assert kv["conflict-resolve-writes"] == "true", node
            assert kv["conflict-resolution-policy"] == "last-update-time", node


def _families(host):
    with urllib.request.urlopen(f"http://{host}:9146/metrics", timeout=5) as r:
        text = r.read().decode()
    fams = {}
    for line in text.splitlines():
        if line.startswith("# TYPE "):
            _, _, name, kind = line.split()
            fams[name] = kind
    assert fams, text[:200]
    return fams


@pytest.mark.skipif(not os.path.exists(f"{REPO}/README.md"), reason="repository not mounted at /repo")
def test_metrics_match_readme_alerts_and_dashboard():
    fams = _families(ALL_DAEMONS[0])
    assert all(n.startswith(PREFIX) for n in fams), sorted(fams)
    assert all(_families(h).keys() == fams.keys() for h in ALL_DAEMONS[1:])

    # Every metric a daemon exposes is described in the README, in both languages ...
    for name in READMES:
        readme = open(f"{REPO}/{name}", encoding="utf-8").read()
        undocumented = sorted(n for n in fams
                              if not re.search(r"`" + re.escape(n[len(PREFIX):]) + r"[`{]", readme))
        assert not undocumented, f"metrics missing from {name}: {undocumented}"

    # ... and everything the alert rules and the dashboard ask for exists.
    for path in ("monitoring/alerts.yml", "monitoring/grafana-dashboard.json"):
        text = open(f"{REPO}/{path}", encoding="utf-8").read()
        used = set(re.findall(PREFIX + r"[a-z0-9_]+", text))
        assert used, path
        missing = sorted(u for u in used if u not in fams and
                         re.sub(r"_(bucket|sum|count)$", "", u) not in fams)
        assert not missing, f"{path} uses metrics no daemon exposes: {missing}"


@pytest.mark.skipif(not os.path.exists(f"{REPO}/README.md"), reason="repository not mounted at /repo")
def test_alert_rules_are_all_listed_in_the_readme():
    rules = re.findall(r"^\s*- alert:\s*(\S+)", open(f"{REPO}/monitoring/alerts.yml").read(), re.M)
    assert len(rules) >= 10
    for name in READMES:
        readme = open(f"{REPO}/{name}", encoding="utf-8").read()
        missing = [r for r in rules if r not in readme]
        assert not missing, f"alert rules missing from {name}: {missing}"
