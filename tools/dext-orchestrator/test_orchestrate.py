#!/usr/bin/env python3
"""Unit tests for orchestrate.py review gating and stage fingerprinting."""

from __future__ import annotations

import argparse
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import orchestrate


def make_checklist(overrides: dict[str, str] | None = None) -> list[dict[str, str]]:
    items = []
    for i in range(1, 8):
        sec = f"§{i} Section {i}"
        status = (overrides or {}).get(str(i), "pass")
        items.append({"section": sec, "status": status, "evidence": "verified"})
    return items


class OrchestratorTests(unittest.TestCase):
    def test_review_approval_requires_complete_non_failing_checklist(self) -> None:
        valid = {
            "approved": True,
            "blocking_issues": [],
            "non_blocking_notes": [],
            "spec_checklist": make_checklist({"2": "blocked_env", "7": "blocked_env"}),
        }
        self.assertTrue(orchestrate.accepted_result("06_final_review_and_audit", valid, review=True))

        rejected = dict(valid, approved=False)
        self.assertFalse(orchestrate.accepted_result("06_final_review_and_audit", rejected, review=True))

        with_blocker = dict(valid, blocking_issues=[{"file": "x", "severity": "high", "description": "d", "fix_guidance": "f"}])
        self.assertFalse(orchestrate.accepted_result("06_final_review_and_audit", with_blocker, review=True))

        contradictory = dict(valid, spec_checklist=make_checklist({"4": "fail"}))
        self.assertFalse(orchestrate.accepted_result("06_final_review_and_audit", contradictory, review=True))

        incomplete = dict(valid, spec_checklist=[e for e in make_checklist() if "§4" not in e["section"]])
        self.assertFalse(orchestrate.accepted_result("06_final_review_and_audit", incomplete, review=True))

    def test_post_remediation_includes_stage_01(self) -> None:
        self.assertIn("01_contracts_and_protocol", orchestrate.POST_REMEDIATION_GATES)
        self.assertEqual(
            orchestrate.POST_REMEDIATION_GATES,
            (
                "01_contracts_and_protocol",
                "02_dext_core_and_userclient",
                "03_host_app_and_client_sdk",
                "04_packaging_and_signing",
                "05_verification_and_fuzz_suite",
            ),
        )

    def test_fingerprint_invalidates_on_upstream_and_verify_cmd_change(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            wt = Path(td)
            prompts = wt / "tools/dext-orchestrator/prompts"
            schemas = wt / "tools/dext-orchestrator/schemas"
            shared = wt / "DriverKit/Shared/include"
            dext = wt / "DriverKit/Dext"
            for d in (prompts, schemas, shared, dext):
                d.mkdir(parents=True)
            for s in orchestrate.build_stages():
                (prompts / s.prompt_file).write_text("prompt", encoding="utf-8")
                (schemas / s.schema_file).write_text("{}", encoding="utf-8")
            (shared / "USBDriverProtocol.h").write_text("#define V 1\n", encoding="utf-8")
            (dext / "USBTransportDriver.cpp").write_text("// drv\n", encoding="utf-8")

            args = argparse.Namespace(
                worktree=str(wt),
                main_git_dir=str(wt),
                model="gpt-6.3-astra",
                reasoning_effort="high",
                max_retries=1,
                force=False,
                only=None,
                from_stage=None,
                dry_run=False,
            )
            orch = orchestrate.Orchestrator(args)
            fp1 = orch.compute_stage_fingerprint("02_dext_core_and_userclient")
            self.assertEqual(fp1, orch.compute_stage_fingerprint("02_dext_core_and_userclient"))

            # Modifying an upstream contract must invalidate downstream stage fingerprints.
            (shared / "USBDriverProtocol.h").write_text("#define V 2\n", encoding="utf-8")
            fp2 = orch.compute_stage_fingerprint("02_dext_core_and_userclient")
            self.assertNotEqual(fp1, fp2)

            # Modifying verify_cmd must invalidate the stage fingerprint.
            orch.stage_map["02_dext_core_and_userclient"].verify_cmd = "echo changed"
            fp3 = orch.compute_stage_fingerprint("02_dext_core_and_userclient")
            self.assertNotEqual(fp2, fp3)

    def test_cache_requires_post_edit_fingerprint_artifacts_and_cacheable(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            wt = Path(td)
            prompts = wt / "tools/dext-orchestrator/prompts"
            schemas = wt / "tools/dext-orchestrator/schemas"
            scripts = wt / "DriverKit/scripts"
            tests = wt / "DriverKit/Tests"
            for d in (prompts, schemas, scripts, tests):
                d.mkdir(parents=True)
            for s in orchestrate.build_stages():
                (prompts / s.prompt_file).write_text("prompt", encoding="utf-8")
                (schemas / s.schema_file).write_text("{}", encoding="utf-8")
            (scripts / "build_bundle.sh").write_text("#!/bin/sh\n", encoding="utf-8")
            args = argparse.Namespace(
                worktree=str(wt),
                main_git_dir=str(wt),
                model="gpt-6.3-astra",
                reasoning_effort="high",
                max_retries=1,
                force=False,
                only=None,
                from_stage=None,
                dry_run=False,
            )
            orch = orchestrate.Orchestrator(args)

            # Non-cacheable stage (05) must never be skipped from cache.
            s05 = orch.stage_map["05_verification_and_fuzz_suite"]
            fp05 = orch.compute_stage_fingerprint(s05.stage_id)
            rec05 = {"gate_passed": True, "codex_rc": 0, "fingerprint": fp05, "result": {"stage_id": s05.stage_id, "status": "completed"}}
            self.assertFalse(orch._can_reuse_cached_stage(s05, rec05, fp05))

            # Packaging stage (04) must never reuse cache and must include signing env + artifacts in fingerprint.
            s04 = orch.stage_map["04_packaging_and_signing"]
            for rel in s04.required_artifacts:
                p = wt / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"bin")
            with mock.patch.dict(os.environ, {"SIGNING_MODE": "dev-adhoc"}, clear=False):
                fp04_adhoc = orch.compute_stage_fingerprint(s04.stage_id)
                rec04 = {"gate_passed": True, "codex_rc": 0, "fingerprint": fp04_adhoc, "result": {"stage_id": s04.stage_id, "status": "completed"}}
                self.assertFalse(orch._can_reuse_cached_stage(s04, rec04, fp04_adhoc))
            with mock.patch.dict(os.environ, {"SIGNING_MODE": "developer-id"}, clear=False):
                fp04_prod = orch.compute_stage_fingerprint(s04.stage_id)
            self.assertNotEqual(fp04_adhoc, fp04_prod)

    def test_active_prompts_match_protocol_v4(self) -> None:
        prompts_dir = Path(__file__).resolve().parent / "prompts"
        p01 = (prompts_dir / "01_contracts_and_protocol.md").read_text(encoding="utf-8")
        p02 = (prompts_dir / "02_dext_core_and_userclient.md").read_text(encoding="utf-8")
        p03 = (prompts_dir / "03_host_app_and_client_sdk.md").read_text(encoding="utf-8")

        self.assertIn("kUSBDriverProtocolVersion = 4u", p01)
        self.assertIn("kUSBDriverSelectorCount = 14", p01)
        self.assertIn("kUSBDriverSelDequeueCompletions", p01)
        self.assertIn("kUSBDriverSelDequeueCompletions", p02)
        self.assertIn("kUSBDriverSelDequeueCompletions", p03)

        obsolete = (
            "kUSBDriverProtocolVersion = 1u",
            "kUSBDriverSelectorCount = 10",
            "kUSBDriverMemDataQueue",
            "IODataQueueMemory",
            "IOConnectSetNotificationPort",
        )
        for name, text in (("01", p01), ("02", p02), ("03", p03)):
            for token in obsolete:
                self.assertNotIn(token, text, f"Obsolete token {token!r} found in stage {name} prompt")


if __name__ == "__main__":
    unittest.main()
