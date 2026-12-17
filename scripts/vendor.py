#!/usr/bin/env python3
"""Maintain vendored source snapshots under src/.

The editable copy lives in src/<repo>.  A full upstream clone lives outside
the repository in the cache; local changes are snapshotted as a commit on a
local branch, replayed onto new upstream commits, then exported back to src/.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "slang"


class VendorError(RuntimeError):
    pass


class UpdateConflict(VendorError):
    pass


def run_git(args, *, git_dir=None, work_tree=None, index_file=None,
            cwd=None, check=True):
    env = os.environ.copy()
    env.setdefault("GIT_AUTHOR_NAME", "slang-mhdlc vendor")
    env.setdefault("GIT_AUTHOR_EMAIL", "vendor@localhost")
    env.setdefault("GIT_COMMITTER_NAME", env["GIT_AUTHOR_NAME"])
    env.setdefault("GIT_COMMITTER_EMAIL", env["GIT_AUTHOR_EMAIL"])
    env["GIT_EDITOR"] = "true"
    env["GIT_TERMINAL_PROMPT"] = "0"
    for key in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"):
        env.pop(key, None)
    if git_dir is not None:
        env["GIT_DIR"] = str(git_dir)
    if work_tree is not None:
        env["GIT_WORK_TREE"] = str(work_tree)
    if index_file is not None:
        env["GIT_INDEX_FILE"] = str(index_file)
    proc = subprocess.run(["git", *map(str, args)], cwd=cwd, env=env,
                          text=True, capture_output=True)
    if check and proc.returncode != 0:
        cmd = " ".join(["git", *map(str, args)])
        raise VendorError(f"{cmd} failed:\n{proc.stderr.strip()}")
    return proc


class Vendor:
    def __init__(self, root=ROOT, lock_path=None, cache_override=None):
        self.root = Path(root).resolve()
        self.lock_path = (Path(lock_path).resolve() if lock_path
                          else self.root / "vendor" / "vendor.lock.json")
        self.lock = json.loads(self.lock_path.read_text())
        cache = cache_override or self.lock.get(
            "cache", "~/.cache/slang-mhdlc/vendor")
        self.cache_dir = Path(os.path.expanduser(cache)).resolve()

    # -- paths and selection -------------------------------------------------

    def select(self, names):
        if not names:
            return list(self.lock["repos"])
        missing = [name for name in names if name not in self.lock["repos"]]
        if missing:
            raise VendorError(f"unknown repo(s): {', '.join(missing)}")
        return list(names)

    def repo(self, name):
        try:
            return self.lock["repos"][name]
        except KeyError:
            raise VendorError(f"unknown repo: {name}") from None

    def dest(self, name):
        return (self.root / self.repo(name)["dest"]).resolve()

    def cache_path(self, name):
        return self.cache_dir / name

    def state_path(self, name):
        return self.cache_dir / "state" / f"{name}.json"

    def staging_path(self, name):
        return self.cache_dir / "work" / name

    # -- git helpers ---------------------------------------------------------

    def _git(self, name, args, **kwargs):
        return run_git(["-C", str(self.cache_path(name)), *args], **kwargs)

    def _repo_git(self, name, args, **kwargs):
        kwargs.setdefault("cwd", self.cache_path(name))
        return run_git(args, git_dir=self.cache_path(name) / ".git", **kwargs)

    def _tree_of(self, name, rev):
        return self._git(name, ["rev-parse", f"{rev}^{{tree}}"]).stdout.strip()

    def _commit_of(self, name, rev):
        return self._git(name, ["rev-parse", f"{rev}^{{commit}}"]).stdout.strip()

    def ensure_cache(self, name, fetch=False):
        repo = self.repo(name)
        cache = self.cache_path(name)
        if not cache.exists():
            cache.parent.mkdir(parents=True, exist_ok=True)
            print(f"[{name}] cloning {repo['url']}")
            run_git(["clone", "--no-checkout", repo["url"], str(cache)])
        if not (cache / ".git").exists():
            raise VendorError(f"[{name}] cache is not a git clone: {cache}")
        remote = self._git(name, ["remote", "get-url", "origin"]).stdout.strip()
        if remote != repo["url"]:
            raise VendorError(
                f"[{name}] cache remote mismatch: {remote} != {repo['url']}")
        shallow = self._git(
            name, ["rev-parse", "--is-shallow-repository"]).stdout.strip()
        if shallow == "true":
            print(f"[{name}] unshallowing cache")
            self._git(name, ["fetch", "--unshallow", "--tags", "origin"])
        if fetch:
            print(f"[{name}] fetching")
            self._git(name, ["fetch", "--tags", "origin"])
        return cache

    def ensure_commit(self, name, rev):
        proc = self._git(name, ["cat-file", "-e", f"{rev}^{{commit}}"],
                         check=False)
        if proc.returncode != 0:
            self._git(name, ["fetch", "--tags", "origin"])
            proc = self._git(name, ["cat-file", "-e", f"{rev}^{{commit}}"],
                             check=False)
        if proc.returncode != 0:
            raise VendorError(f"[{name}] commit not found: {rev}")
        return self._commit_of(name, rev)

    def _gitlink_paths(self, name, rev):
        proc = self._repo_git(name, ["ls-tree", "-r", "-z", rev])
        paths = []
        for entry in proc.stdout.split("\0"):
            if not entry:
                continue
            meta, path = entry.split("\t", 1)
            if meta.split()[0] == "160000":
                paths.append(path)
        return paths

    def _worktree_tree(self, name, work_tree, start_rev):
        fd, path = tempfile.mkstemp(prefix=f"vendor-{name}-", suffix=".index")
        os.close(fd)
        index = Path(path)
        index.unlink()
        try:
            self._repo_git(name, ["read-tree", start_rev], index_file=index)
            add_args = ["add", "-A"]
            gitlinks = self._gitlink_paths(name, start_rev)
            if gitlinks:
                add_args.append("--")
                add_args.append(".")
                add_args.extend(
                    f":(exclude,literal){path}" for path in gitlinks)
            self._repo_git(name, add_args, work_tree=work_tree,
                           index_file=index, cwd=work_tree)
            return self._repo_git(
                name, ["write-tree"], index_file=index).stdout.strip()
        finally:
            index.unlink(missing_ok=True)

    # -- lock and patches ----------------------------------------------------

    def save_lock(self):
        tmp = self.lock_path.with_name(self.lock_path.name + ".tmp")
        tmp.write_text(
            json.dumps(self.lock, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")
        os.replace(tmp, self.lock_path)

    def _patch_relpath(self, name, repo):
        return repo.get("patch") or f"vendor/patches/{name}/local.patch"

    def _write_patch(self, name, base, commit, repo):
        rel = self._patch_relpath(name, repo)
        patch_path = (self.root / rel).resolve()
        diff = self._git(
            name, ["diff", "--binary", "--no-color", base, commit]).stdout
        if diff.strip():
            patch_path.parent.mkdir(parents=True, exist_ok=True)
            patch_path.write_text(diff, encoding="utf-8")
            repo["patch"] = rel
        else:
            if patch_path.exists():
                patch_path.unlink()
            repo["patch"] = None

    # -- commands ------------------------------------------------------------

    def snapshot(self, name):
        repo = self.repo(name)
        self.ensure_cache(name)
        base = repo["base"]
        self.ensure_commit(name, base)
        dest = self.dest(name)
        if not dest.is_dir():
            raise VendorError(f"[{name}] source tree missing: {dest}")

        tree = self._worktree_tree(name, dest, base)
        base_tree = self._tree_of(name, base)
        if tree == base_tree:
            commit = base
            note = "clean"
        else:
            commit = self._git(
                name, ["commit-tree", tree, "-p", base,
                       "-m", f"vendor snapshot: {name}"]).stdout.strip()
            note = "local changes"
        self._git(name, ["update-ref", f"refs/heads/{repo['branch']}", commit])
        self._write_patch(name, base, commit, repo)
        repo["localTree"] = tree
        if not repo.get("ref"):
            repo["ref"] = self._git(
                name, ["rev-parse", "--short", base]).stdout.strip()
        self.save_lock()
        print(f"[{name}] snapshot {tree[:12]} ({note})")
        return commit

    def init(self, names=None):
        for name in self.select(names):
            self.ensure_cache(name)
            self.snapshot(name)

    def status(self, names=None, fetch=False):
        rows = []
        for name in self.select(names):
            repo = self.repo(name)
            row = {
                "name": name,
                "base": repo.get("base"),
                "state": "unknown",
                "patch": bool(repo.get("patch")),
                "cache": self.cache_path(name).exists(),
                "update": self.state_path(name).exists(),
            }
            if not row["cache"]:
                row["state"] = "cache-missing"
            elif not self.dest(name).is_dir():
                row["state"] = "src-missing"
            else:
                try:
                    if fetch:
                        self._git(name, ["fetch", "--tags", "origin"])
                    base = repo["base"]
                    self.ensure_commit(name, base)
                    tree = self._worktree_tree(name, self.dest(name), base)
                    expected = repo.get("localTree")
                    if expected is None:
                        row["state"] = "uninitialized"
                    elif tree == expected:
                        row["state"] = "clean"
                    else:
                        row["state"] = "dirty"
                    row["tree"] = tree
                    row["expected"] = expected
                except VendorError as exc:
                    row["state"] = "error"
                    row["error"] = str(exc)
            rows.append(row)
            print(f"{name:<20} {row['state']:<14} "
                  f"base={(row.get('base') or '')[:12]} "
                  f"patch={'yes' if row['patch'] else 'no'} "
                  f"cache={'ok' if row['cache'] else 'missing'}"
                  f"{' update=in-progress' if row['update'] else ''}")
            if row.get("error"):
                print(f"  {row['error'].splitlines()[0]}")
        return rows

    def _patched_tree(self, name, base, patch_path):
        fd, path = tempfile.mkstemp(prefix=f"vendor-{name}-", suffix=".index")
        os.close(fd)
        index = Path(path)
        index.unlink()
        try:
            self._repo_git(name, ["read-tree", base], index_file=index)
            self._repo_git(
                name, ["apply", "--cached", "--binary", str(patch_path)],
                index_file=index)
            return self._repo_git(
                name, ["write-tree"], index_file=index).stdout.strip()
        finally:
            index.unlink(missing_ok=True)

    def check(self, names=None):
        errors = []
        selected = self.select(names)
        for name in selected:
            repo = self.repo(name)
            if self.state_path(name).exists():
                errors.append(
                    f"{name}: update in progress (run continue or abort)")
            if not self.cache_path(name).exists():
                errors.append(f"{name}: cache missing ({self.cache_path(name)})")
                continue
            if not self.dest(name).is_dir():
                errors.append(f"{name}: source tree missing ({self.dest(name)})")
                continue
            try:
                base = repo["base"]
                self.ensure_commit(name, base)
                expected = repo.get("localTree")
                if expected is None:
                    errors.append(f"{name}: localTree not initialized (run init)")
                    continue
                tree = self._worktree_tree(name, self.dest(name), base)
                if tree != expected:
                    errors.append(
                        f"{name}: src tree {tree[:12]} != lock localTree "
                        f"{expected[:12]} (local edits not snapshotted?)")
                branch = repo["branch"]
                proc = self._git(
                    name, ["rev-parse", "-q", "--verify",
                           f"refs/heads/{branch}"], check=False)
                if proc.returncode != 0:
                    errors.append(f"{name}: local branch {branch} missing")
                else:
                    branch_tree = self._tree_of(name, f"refs/heads/{branch}")
                    if branch_tree != expected:
                        errors.append(
                            f"{name}: local branch tree {branch_tree[:12]} "
                            f"!= lock localTree {expected[:12]}")
                patch_rel = repo.get("patch")
                base_tree = self._tree_of(name, base)
                if patch_rel:
                    patch_path = (self.root / patch_rel).resolve()
                    if not patch_path.exists():
                        errors.append(
                            f"{name}: patch file missing ({patch_rel})")
                    else:
                        try:
                            patched = self._patched_tree(
                                name, base, patch_path)
                        except VendorError as exc:
                            errors.append(
                                f"{name}: patch does not apply: {exc}")
                        else:
                            if patched != expected:
                                errors.append(
                                    f"{name}: base+patch tree {patched[:12]} "
                                    f"!= localTree {expected[:12]}")
                elif expected != base_tree:
                    errors.append(
                        f"{name}: local changes but lock has no patch")
            except VendorError as exc:
                errors.append(f"{name}: {exc}")
        if errors:
            for err in errors:
                print(f"FAIL {err}")
            return 1
        print(f"ok: {', '.join(selected)}")
        return 0

    # -- update / export -----------------------------------------------------

    @staticmethod
    def _looks_like_sha(ref):
        return bool(re.fullmatch(r"[0-9a-fA-F]{4,40}", ref))

    def _resolve_ref(self, name, ref):
        candidates = []
        if not self._looks_like_sha(ref):
            candidates.append(f"refs/remotes/origin/{ref}")
        candidates.append(ref)
        if not self._looks_like_sha(ref):
            candidates.append(f"origin/{ref}")
        for candidate in candidates:
            proc = self._git(
                name, ["rev-parse", "-q", "--verify", f"{candidate}^{{commit}}"],
                check=False)
            if proc.returncode == 0:
                return proc.stdout.strip()
        if self._looks_like_sha(ref):
            self._git(name, ["fetch", "origin", ref], check=False)
            proc = self._git(
                name, ["rev-parse", "-q", "--verify", f"{ref}^{{commit}}"],
                check=False)
            if proc.returncode == 0:
                return proc.stdout.strip()
        raise VendorError(f"[{name}] cannot resolve ref: {ref}")

    def _remove_worktree(self, name, path):
        self._git(name, ["worktree", "remove", "--force", "--force",
                         str(path)], check=False)
        self._git(name, ["worktree", "prune"], check=False)
        if path.exists():
            shutil.rmtree(path, ignore_errors=True)

    def _ensure_worktree(self, name, commit):
        path = self.staging_path(name)
        if path.exists():
            self._remove_worktree(name, path)
        path.parent.mkdir(parents=True, exist_ok=True)
        self._git(name, ["worktree", "add", "--detach", str(path), commit])
        return path

    def _has_conflicts(self, worktree):
        proc = run_git(["status", "--porcelain"], cwd=worktree)
        conflict_states = {"UU", "AA", "DD", "AU", "UA", "DU", "UD"}
        return any(line[:2] in conflict_states
                   for line in proc.stdout.splitlines())

    def _write_state(self, name, state):
        path = self.state_path(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")

    def _clear_state(self, name):
        self.state_path(name).unlink(missing_ok=True)

    def read_update_state(self, name):
        path = self.state_path(name)
        if not path.exists():
            raise VendorError(f"[{name}] no update in progress")
        return json.loads(path.read_text())

    def _export_from_staging(self, name, staging, expected_commit):
        run_git(["submodule", "update", "--init", "--recursive"], cwd=staging)
        expected_tree = run_git(
            ["rev-parse", "HEAD^{tree}"], cwd=staging).stdout.strip()
        commit_tree = self._tree_of(name, expected_commit)
        if commit_tree != expected_tree:
            raise VendorError(
                f"[{name}] staging HEAD tree {expected_tree[:12]} "
                f"!= expected {commit_tree[:12]}")
        if not shutil.which("rsync"):
            raise VendorError("rsync is required to export vendored trees")

        dest = self.dest(name)
        dest.parent.mkdir(parents=True, exist_ok=True)
        tmp = dest.parent / f".{dest.name}.vendor-tmp"
        backup = dest.parent / f".{dest.name}.vendor-backup"
        for path in (tmp, backup):
            if path.exists():
                shutil.rmtree(path)

        proc = subprocess.run(
            ["rsync", "-a", "--delete", "--exclude=.git",
             "--exclude=.DS_Store", f"{staging}/", f"{tmp}/"],
            text=True, capture_output=True)
        if proc.returncode != 0:
            shutil.rmtree(tmp, ignore_errors=True)
            raise VendorError(
                f"[{name}] rsync failed:\n{proc.stderr.strip()}")

        had_dest = dest.exists()
        if had_dest:
            os.replace(dest, backup)
        try:
            os.replace(tmp, dest)
            actual = self._worktree_tree(name, dest, expected_commit)
            if actual != expected_tree:
                raise VendorError(
                    f"[{name}] export verification failed: "
                    f"{actual[:12]} != {expected_tree[:12]}")
        except Exception:
            shutil.rmtree(dest, ignore_errors=True)
            if had_dest and backup.exists():
                os.replace(backup, dest)
            raise
        if backup.exists():
            shutil.rmtree(backup)

    def update(self, name, ref):
        if self.state_path(name).exists():
            raise VendorError(
                f"[{name}] update already in progress; run continue or abort first")
        repo = self.repo(name)
        self.ensure_cache(name)
        self.snapshot(name)
        self.ensure_cache(name, fetch=True)

        old_base = repo["base"]
        new_base = self._resolve_ref(name, ref)
        if new_base == old_base:
            print(f"[{name}] already at {ref} ({new_base[:12]})")
            return

        branch = repo["branch"]
        local_commit = self._commit_of(name, f"refs/heads/{branch}")
        has_local = local_commit != old_base
        staging = self._ensure_worktree(name, new_base)
        if has_local:
            proc = run_git(
                ["cherry-pick", "--no-gpg-sign", local_commit],
                cwd=staging, check=False)
            if proc.returncode != 0:
                if self._has_conflicts(staging):
                    self._write_state(name, {
                        "repo": name,
                        "oldBase": old_base,
                        "newBase": new_base,
                        "ref": ref,
                        "localCommit": local_commit,
                        "srcTree": repo.get("localTree"),
                        "staging": str(staging),
                    })
                    raise UpdateConflict(
                        f"[{name}] conflicts in {staging}; resolve and stage "
                        f"them, then run: python3 scripts/vendor.py continue "
                        f"{name}")
                self._remove_worktree(name, staging)
                raise VendorError(
                    f"[{name}] cherry-pick failed:\n"
                    f"{proc.stderr.strip()}\n{proc.stdout.strip()}")

        result_commit = run_git(
            ["rev-parse", "HEAD"], cwd=staging).stdout.strip()
        self._export_from_staging(name, staging, result_commit)
        self._git(name, ["update-ref", f"refs/heads/{branch}", result_commit])
        repo["base"] = new_base
        repo["ref"] = ref
        repo["localTree"] = self._tree_of(name, result_commit)
        self._write_patch(name, new_base, result_commit, repo)
        self.save_lock()
        self._remove_worktree(name, staging)
        self._clear_state(name)
        print(f"[{name}] updated {old_base[:12]} -> {new_base[:12]} "
              f"(tree {repo['localTree'][:12]})")

    def continue_update(self, name):
        state = self.read_update_state(name)
        repo = self.repo(name)
        staging = Path(state["staging"])
        if not staging.exists():
            raise VendorError(f"[{name}] staging worktree missing: {staging}")

        current = self._worktree_tree(
            name, self.dest(name), state["oldBase"])
        if current != state["srcTree"]:
            raise VendorError(
                f"[{name}] src changed during update; abort and re-run update")
        if self._has_conflicts(staging):
            raise VendorError(
                f"[{name}] unresolved conflicts; resolve and stage them first")

        cherry = run_git(
            ["rev-parse", "-q", "--verify", "CHERRY_PICK_HEAD"],
            cwd=staging, check=False)
        if cherry.returncode == 0:
            proc = run_git(
                ["cherry-pick", "--continue"], cwd=staging, check=False)
            if proc.returncode != 0:
                raise VendorError(
                    f"[{name}] cherry-pick --continue failed:\n"
                    f"{proc.stderr.strip()}")

        result_commit = run_git(
            ["rev-parse", "HEAD"], cwd=staging).stdout.strip()
        self._export_from_staging(name, staging, result_commit)
        self._git(name, ["update-ref", f"refs/heads/{repo['branch']}",
                         result_commit])
        repo["base"] = state["newBase"]
        repo["ref"] = state["ref"]
        repo["localTree"] = self._tree_of(name, result_commit)
        self._write_patch(name, state["newBase"], result_commit, repo)
        self.save_lock()
        self._remove_worktree(name, staging)
        self._clear_state(name)
        print(f"[{name}] continued: {state['oldBase'][:12]} -> "
              f"{state['newBase'][:12]} (tree {repo['localTree'][:12]})")

    def abort_update(self, name):
        state = self.read_update_state(name)
        staging = Path(state["staging"])
        if staging.exists():
            run_git(["cherry-pick", "--abort"], cwd=staging, check=False)
        self._remove_worktree(name, staging)
        self._clear_state(name)
        print(f"[{name}] update aborted; src untouched")

    def export(self, name, force=False):
        if self.state_path(name).exists():
            raise VendorError(
                f"[{name}] update in progress; run continue or abort first")
        repo = self.repo(name)
        self.ensure_cache(name)
        expected = repo.get("localTree")
        if expected is None:
            raise VendorError(f"[{name}] not initialized (run init)")
        current = self._worktree_tree(name, self.dest(name), repo["base"])
        if current != expected and not force:
            raise VendorError(
                f"[{name}] src has unsnapshotted changes; "
                f"run snapshot first or use --force")
        commit = self._commit_of(name, f"refs/heads/{repo['branch']}")
        staging = self._ensure_worktree(name, commit)
        try:
            self._export_from_staging(name, staging, commit)
        except Exception:
            print(f"[{name}] staging kept at {staging}")
            raise
        self._remove_worktree(name, staging)
        print(f"[{name}] exported {commit[:12]}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=str(ROOT), help=argparse.SUPPRESS)
    ap.add_argument("--lock", default=None)
    ap.add_argument("--cache", default=None)
    sub = ap.add_subparsers(dest="command", required=True)

    p = sub.add_parser("init")
    p.add_argument("repos", nargs="*")

    p = sub.add_parser("status")
    p.add_argument("repos", nargs="*")
    p.add_argument("--fetch", action="store_true")

    p = sub.add_parser("snapshot")
    p.add_argument("repos", nargs="*")

    p = sub.add_parser("update")
    p.add_argument("repo")
    p.add_argument("--ref", required=True)

    p = sub.add_parser("continue")
    p.add_argument("repo")

    p = sub.add_parser("abort")
    p.add_argument("repo")

    p = sub.add_parser("export")
    p.add_argument("repos", nargs="*")
    p.add_argument("--force", action="store_true")

    p = sub.add_parser("check")
    p.add_argument("repos", nargs="*")

    args = ap.parse_args(argv)
    try:
        v = Vendor(root=args.root, lock_path=args.lock,
                   cache_override=args.cache)
        if args.command == "init":
            v.init(args.repos or None)
        elif args.command == "status":
            v.status(args.repos or None, fetch=args.fetch)
        elif args.command == "snapshot":
            for name in v.select(args.repos or None):
                v.snapshot(name)
        elif args.command == "update":
            v.update(args.repo, args.ref)
        elif args.command == "continue":
            v.continue_update(args.repo)
        elif args.command == "abort":
            v.abort_update(args.repo)
        elif args.command == "export":
            for name in v.select(args.repos or None):
                v.export(name, force=args.force)
        elif args.command == "check":
            return v.check(args.repos or None)
    except UpdateConflict as exc:
        print(f"conflict: {exc}", file=sys.stderr)
        return 2
    except VendorError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
