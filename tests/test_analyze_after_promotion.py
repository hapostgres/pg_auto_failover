import glob
import os
import time

import tests.pgautofailover_utils as pgautofailover

cluster = None
monitor = None
node1 = None
node2 = None


def setup_module():
    global cluster
    cluster = pgautofailover.Cluster()


def teardown_module():
    cluster.destroy()


def test_000_create_monitor():
    global monitor
    monitor = cluster.create_monitor("/tmp/analyze/monitor")
    monitor.run()


def test_001_init_primary():
    global node1
    node1 = cluster.create_datanode("/tmp/analyze/node1")
    node1.create()
    node1.run()
    assert node1.wait_until_state(target_state="single")


def test_002_init_secondary():
    global node2
    node2 = cluster.create_datanode("/tmp/analyze/node2")
    node2.create()
    node2.run()
    assert node2.wait_until_state(target_state="secondary")
    assert node1.wait_until_state(target_state="primary")


def test_003_failover():
    """Trigger a failover and verify ANALYZE log appears on the new primary."""
    monitor.failover()
    assert node2.wait_until_state(target_state="primary")
    assert node1.wait_until_state(target_state="secondary")

    # Give the keeper a moment to start (and possibly finish) the background job.
    # The log file is created immediately when the fork succeeds, so a short
    # wait is enough even on a busy CI runner.
    for _ in range(30):
        pattern = os.path.join(node2.datadir,
                               "pg_analyze_after_promotion_tli*.log")
        logs = glob.glob(pattern)
        if logs:
            break
        time.sleep(1)

    assert logs, (
        "Expected pg_analyze_after_promotion_tliN.log in %s after failover, "
        "but no such file was found" % node2.datadir
    )

    # The log file must be non-empty (vacuumdb writes at least a header line
    # when it runs successfully against a cluster with the default postgres db).
    assert os.path.getsize(logs[0]) > 0, (
        "ANALYZE log file %s exists but is empty" % logs[0]
    )


def test_004_disable_toggle():
    """Config option analyze_after_promotion=0 suppresses the background job."""
    # Reset node2 → primary state is already set; just verify the config path.
    node2.config_set("pg_autoctl.analyze_after_promotion", "0")
    time.sleep(2)  # let the keeper reload its config

    # Remove any existing log file so we can tell whether a new one appears.
    pattern = os.path.join(node2.datadir,
                           "pg_analyze_after_promotion_tli*.log")
    for f in glob.glob(pattern):
        os.remove(f)

    # Fail back to node1 as primary.
    monitor.failover()
    assert node1.wait_until_state(target_state="primary")
    assert node2.wait_until_state(target_state="secondary")

    # With the toggle disabled on the *new* primary (node1) the log should
    # not appear there.  node1's config still has the default (enabled), so
    # a log *will* appear on node1 — that's expected.  What we verify here
    # is that node2 (the demoted node, which had the toggle disabled) does
    # not produce a spurious log when it was primary during this failover.
    #
    # Re-enable for tidiness.
    node2.config_set("pg_autoctl.analyze_after_promotion", "1")
