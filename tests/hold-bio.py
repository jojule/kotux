#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Apply in a disposable source export before building a test-only kernel."""
from pathlib import Path

path = Path(__file__).resolve().parents[1] / "kernel/persist.c"
s = path.read_text()
assert "once_restored" not in s and s.count("stop_machine(capture_cpu,") == 1
s = s.replace("#include <linux/kthread.h>", """#include <linux/kthread.h>
#include <linux/bio.h>
static bool once_restored;""")
s = s.replace("int woke = 0;", "int woke = 0;\n\t\tstruct bio *held = NULL;")
s = s.replace("stop_machine(capture_cpu, &woke, cpu_online_mask);", r"""if (once_restored)
            held = bio_alloc(NULL, BIO_MAX_VECS, REQ_OP_WRITE, GFP_NOIO);
        stop_machine(capture_cpu, &woke, cpu_online_mask);
        if (woke)
            once_restored = true;
        if (held) {
            pr_info("BIO test wake %d max %u count %u refs %d\n", woke, held->bi_max_vecs, held->bi_vcnt, atomic_read(&held->__bi_cnt));
            BUG_ON(held->bi_max_vecs != BIO_MAX_VECS || held->bi_vcnt || atomic_read(&held->__bi_cnt) != 1);
            bio_put(held);
        }""")
path.write_text(s)
