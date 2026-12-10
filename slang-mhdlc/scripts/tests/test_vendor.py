#!/usr/bin/env python3
"""Tests for scripts/vendor.py using temporary local Git repositories."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import vendor


class VendorTestCase(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="vendor-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)

        self.env = os.environ.copy()
        self.env.update({
            "GIT_AUTHOR_NAME": "Test",
            "GIT_AUTHOR_EMAIL": "test@example.com",
            "GIT_COMMITTER_NAME": "Test",
            "GIT_COMMITTER_EMAIL": "test@example.com",
            "GIT_TERMINAL_PROMPT": "0",
            "GIT_CONFIG_NOSYSTEM": "1",
        })

        self.upstream = self.tmp / "upstream"
        self.upstream.mkdir()
        self.git(self.upstream, "init", "-q", "-b", "main")
        (self.upstream / "a.txt").write_text("a\nb\nc\n")
        (self.upstream / "dir").mkdir()
        (self.upstream / "dir" / "b.txt").write_text("x\n")
        (self.upstream / "blob.bin").write_bytes(b"\x00\x01\x02")
        self.base = self.commit_upstream("base")

        self.ws = self.tmp / "ws"
        self.src = self.ws / "src" / "foo"
        self.src.parent.mkdir(parents=True)
        shutil.copytree(self.upstream, self.src,
                        ignore=shutil.ignore_patterns(".git"))

        self.lock_path = self.ws / "vendor" / "vendor.lock.json"
        self.lock_path.parent.mkdir(parents=True)
        self.lock_path.write_text(json.dumps({
            "schema": 1,
            "cache": str(self.tmp / "cache"),
            "repos": {
                "foo": {
                    "url": str(self.upstream),
                    "base": self.base,
                    "ref": "base",
                    "dest": "src/foo",
                    "branch": "mhdlc/local",
                    "localTree": None,
                    "patch": "vendor/patches/foo/local.patch",
                }
            },
        }, indent=2) + "\n")

        self.v = vendor.Vendor(root=self.ws, lock_path=self.lock_path)

    def git(self, cwd, *args, check=True):
        return subprocess.run(
            ["git", "-C", str(cwd), *args],
            text=True, capture_output=True, check=check, env=self.env,
        )

    def commit_upstream(self, message):
        self.git(self.upstream, "add", "-A")
        self.git(self.upstream, "commit", "-qm", message)
        return self.git(self.upstream, "rev-parse", "HEAD").stdout.strip()

    def read_lock(self):
        return json.loads(self.lock_path.read_text())

    def test_init_snapshots_local_changes(self):
        (self.src / "a.txt").write_text("a\nb\nc\nlocal\n")

        self.v.init(["foo"])

        lock = self.read_lock()["repos"]["foo"]
        self.assertEqual(lock["base"], self.base)
        self.assertNotEqual(
            lock["localTree"],
            self.git(self.upstream, "rev-parse", f"{self.base}^{{tree}}").stdout.strip(),
        )
        patch = self.ws / lock["patch"]
        self.assertTrue(patch.exists())
        self.assertIn("+local", patch.read_text())
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_status_and_check_detect_unsnapshotted_edit(self):
        self.v.init(["foo"])
        self.assertEqual(self.v.check(["foo"]), 0)

        (self.src / "a.txt").write_text("a\nb\nc\ndirty\n")

        row = self.v.status(["foo"])[0]
        self.assertEqual(row["state"], "dirty")
        self.assertEqual(self.v.check(["foo"]), 1)

    def test_update_merges_non_conflicting_upstream_change(self):
        (self.src / "a.txt").write_text("a\nb\nc\nlocal\n")
        self.v.init(["foo"])

        (self.upstream / "c.txt").write_text("upstream\n")
        (self.upstream / "dir" / "b.txt").unlink()
        new_base = self.commit_upstream("upstream change")

        self.v.update("foo", new_base)

        self.assertEqual((self.src / "c.txt").read_text(), "upstream\n")
        self.assertFalse((self.src / "dir" / "b.txt").exists())
        self.assertIn("local", (self.src / "a.txt").read_text())
        lock = self.read_lock()["repos"]["foo"]
        self.assertEqual(lock["base"], new_base)
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_update_conflict_preserves_src_until_continue(self):
        (self.src / "a.txt").write_text("a\nlocal\nc\n")
        self.v.init(["foo"])

        (self.upstream / "a.txt").write_text("a\nupstream\nc\n")
        new_base = self.commit_upstream("conflict")

        with self.assertRaises(vendor.UpdateConflict):
            self.v.update("foo", new_base)

        self.assertEqual((self.src / "a.txt").read_text(), "a\nlocal\nc\n")
        state = self.v.read_update_state("foo")
        staging = Path(state["staging"])
        self.assertIn("<<<<<<<", (staging / "a.txt").read_text())

        with self.assertRaises(vendor.VendorError):
            self.v.continue_update("foo")

        (staging / "a.txt").write_text("a\nresolved\nc\n")
        self.git(staging, "add", "a.txt")
        self.v.continue_update("foo")

        self.assertEqual((self.src / "a.txt").read_text(), "a\nresolved\nc\n")
        lock = self.read_lock()["repos"]["foo"]
        self.assertEqual(lock["base"], new_base)
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_update_auto_snapshots_edits_made_after_init(self):
        self.v.init(["foo"])
        (self.src / "a.txt").write_text("a\nb\nc\nlate\n")
        (self.upstream / "new.txt").write_text("new\n")
        new_base = self.commit_upstream("new file")

        self.v.update("foo", new_base)

        self.assertIn("late", (self.src / "a.txt").read_text())
        self.assertTrue((self.src / "new.txt").exists())
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_binary_local_change_survives_update(self):
        self.v.init(["foo"])
        (self.src / "blob.bin").write_bytes(b"\x00\xff\x02")
        (self.upstream / "new.txt").write_text("new\n")
        new_base = self.commit_upstream("new file")

        self.v.update("foo", new_base)

        self.assertEqual((self.src / "blob.bin").read_bytes(), b"\x00\xff\x02")
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_abort_update_keeps_src_and_clears_state(self):
        (self.src / "a.txt").write_text("a\nlocal\nc\n")
        self.v.init(["foo"])
        (self.upstream / "a.txt").write_text("a\nupstream\nc\n")
        new_base = self.commit_upstream("conflict")

        with self.assertRaises(vendor.UpdateConflict):
            self.v.update("foo", new_base)

        self.v.abort_update("foo")

        self.assertEqual((self.src / "a.txt").read_text(), "a\nlocal\nc\n")
        self.assertFalse(self.v.state_path("foo").exists())
        self.assertFalse(self.v.staging_path("foo").exists())
        lock = self.read_lock()["repos"]["foo"]
        self.assertEqual(lock["base"], self.base)
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_gitlink_content_is_not_captured_as_files(self):
        parent = self.tmp / "parent"
        parent.mkdir()
        self.git(parent, "init", "-q", "-b", "main")
        (parent / "a.txt").write_text("a\n")
        (parent / "ext" / "sub").mkdir(parents=True)
        (parent / "ext" / "sub" / "f.h").write_text("h\n")
        self.git(parent, "add", "a.txt")
        self.git(parent, "update-index", "--add", "--cacheinfo",
                 f"160000,{'1' * 40},ext/sub")
        self.git(parent, "commit", "-qm", "base with gitlink")
        base = self.git(parent, "rev-parse", "HEAD").stdout.strip()

        ws2 = self.tmp / "ws2"
        src2 = ws2 / "src" / "foo"
        src2.parent.mkdir(parents=True)
        shutil.copytree(parent, src2, ignore=shutil.ignore_patterns(".git"))
        (src2 / "ext" / "sub" / ".git").write_text(
            "gitdir: ../../.git/modules/ext/sub\n")
        lock2 = ws2 / "vendor" / "vendor.lock.json"
        lock2.parent.mkdir(parents=True)
        lock2.write_text(json.dumps({
            "schema": 1,
            "cache": str(self.tmp / "cache2"),
            "repos": {
                "foo": {
                    "url": str(parent),
                    "base": base,
                    "ref": "base",
                    "dest": "src/foo",
                    "branch": "mhdlc/local",
                    "localTree": None,
                    "patch": "vendor/patches/foo/local.patch",
                }
            },
        }, indent=2) + "\n")
        v2 = vendor.Vendor(root=ws2, lock_path=lock2)

        v2.init(["foo"])

        lock = json.loads(lock2.read_text())["repos"]["foo"]
        self.assertEqual(
            lock["localTree"],
            self.git(parent, "rev-parse", f"{base}^{{tree}}").stdout.strip())
        self.assertIsNone(lock["patch"])
        self.assertEqual(v2.check(["foo"]), 0)

    def test_check_rejects_tampered_patch(self):
        (self.src / "a.txt").write_text("a\nb\nc\nlocal\n")
        self.v.init(["foo"])
        patch = self.ws / self.read_lock()["repos"]["foo"]["patch"]
        patch.write_text("not a patch\n")

        self.assertEqual(self.v.check(["foo"]), 1)

    def test_operations_refuse_while_update_in_progress(self):
        (self.src / "a.txt").write_text("a\nlocal\nc\n")
        self.v.init(["foo"])
        (self.upstream / "a.txt").write_text("a\nupstream\nc\n")
        new_base = self.commit_upstream("conflict")

        with self.assertRaises(vendor.UpdateConflict):
            self.v.update("foo", new_base)

        self.assertEqual(self.v.check(["foo"]), 1)
        with self.assertRaises(vendor.VendorError):
            self.v.update("foo", new_base)
        with self.assertRaises(vendor.VendorError):
            self.v.export("foo", force=True)

    def test_update_without_local_changes(self):
        self.v.init(["foo"])

        (self.upstream / "new.txt").write_text("new\n")
        new_base = self.commit_upstream("new file")

        self.v.update("foo", new_base)

        self.assertTrue((self.src / "new.txt").exists())
        lock = self.read_lock()["repos"]["foo"]
        self.assertIsNone(lock["patch"])
        self.assertEqual(
            lock["localTree"],
            self.git(self.upstream, "rev-parse", f"{new_base}^{{tree}}").stdout.strip(),
        )
        self.assertEqual(self.v.check(["foo"]), 0)

    def test_export_force_restores_src_from_cache(self):
        self.v.init(["foo"])
        original = (self.src / "a.txt").read_text()

        (self.src / "a.txt").write_text("broken\n")
        with self.assertRaises(vendor.VendorError):
            self.v.export("foo")

        self.v.export("foo", force=True)
        self.assertEqual((self.src / "a.txt").read_text(), original)
        self.assertEqual(self.v.check(["foo"]), 0)


if __name__ == "__main__":
    unittest.main()
