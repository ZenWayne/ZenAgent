"""Unit tests for deploy/ci/doc_checks.py."""

from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile
import unittest

from deploy.ci import doc_checks as dc


def _init_repo(repo: Path) -> None:
    repo.mkdir(parents=True, exist_ok=True)
    subprocess.run(["git", "init", "-q", str(repo)], check=True)
    subprocess.run(["git", "-C", str(repo), "config", "user.email", "ci@test.local"], check=True)
    subprocess.run(["git", "-C", str(repo), "config", "user.name", "CI"], check=True)


class DocChecksTest(unittest.TestCase):
    def test_valid_links_and_clean_diff_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            _init_repo(repo)
            (repo / "docs").mkdir()
            (repo / "docs" / "target.md").write_text("# Target\n", encoding="utf-8")
            (repo / "docs" / "index.md").write_text("# Index\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
            base_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            (repo / "docs" / "index.md").write_text(
                "# Index\n\n"
                "See [target](target.md#section), [ext](https://example.com), "
                "`[ignored](missing.md)` and:\n"
                "```markdown\n"
                "[also-ignored](does-not-exist.md)\n"
                "```\n",
                encoding="utf-8",
            )
            subprocess.run(["git", "-C", str(repo), "add", "docs/index.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "docs"], check=True)

            res = dc.run_doc_checks(repo, base_sha=base_sha)
            self.assertTrue(res["passed"])
            self.assertTrue(res["diff_check_ok"])
            self.assertEqual(res["link_errors"], [])
            self.assertEqual(res["checked_markdown_files"], ["docs/index.md"])

    def test_broken_relative_link_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            _init_repo(repo)
            (repo / "README.md").write_text("Broken [link](docs/missing.md)\n", encoding="utf-8")
            errors = dc.check_markdown_links(repo, ["README.md"])
            self.assertEqual(len(errors), 1)
            self.assertIn("broken relative link: docs/missing.md", errors[0])

    def test_link_escaping_repo_root_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            _init_repo(repo)
            (repo / "README.md").write_text("Escape [link](../../etc/passwd)\n", encoding="utf-8")
            errors = dc.check_markdown_links(repo, ["README.md"])
            self.assertEqual(len(errors), 1)
            self.assertIn("escapes repo root", errors[0])

    def test_trailing_whitespace_fails_diff_check(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            _init_repo(repo)
            (repo / "README.md").write_text("v1\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
            base_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            (repo / "README.md").write_text("v2 with trailing space   \n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "ws"], check=True)

            log_path = Path(tmp) / "ci.log"
            rc = dc.main(["--source", str(repo), "--base-sha", base_sha, "--log-path", str(log_path)])
            self.assertEqual(rc, 1)
            self.assertIn("diff_check_ok=False", log_path.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
