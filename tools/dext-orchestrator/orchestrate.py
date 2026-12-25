#!/usr/bin/env python3
"""DAG-based Codex (gpt-6.3-astra) orchestration workflow for USBDriverKit .dext."""

from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import hashlib
import json
import os
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional


@dataclass
class StageSpec:
    stage_id: str
    prompt_file: str
    schema_file: str
    verify_cmd: Optional[str] = None
    is_review: bool = False
    depends_on: List[str] = field(default_factory=list)
    input_roots: List[str] = field(default_factory=list)
    required_artifacts: List[str] = field(default_factory=list)
    cacheable: bool = True


PACKAGING_ENV_KEYS = (
    "SIGNING_MODE",
    "CODE_SIGN_IDENTITY",
    "DEXT_PROFILE",
    "HOST_PROFILE",
    "NOTARIZE_PROFILE",
    "DRIVERKIT_DEPLOYMENT_TARGET",
    "MACOS_DEPLOYMENT_TARGET",
)
POST_REMEDIATION_GATES = (
    "01_contracts_and_protocol",
    "02_dext_core_and_userclient",
    "03_host_app_and_client_sdk",
    "04_packaging_and_signing",
    "05_verification_and_fuzz_suite",
)
REQUIRED_SPEC_SECTIONS = tuple(str(i) for i in range(1, 8))


def build_stages() -> List[StageSpec]:
    return [
        StageSpec(
            stage_id="01_contracts_and_protocol",
            prompt_file="01_contracts_and_protocol.md",
            schema_file="stage_result.schema.json",
            verify_cmd=(
                'set -euo pipefail; mkdir -p .tmp/gate01; '
                'DK_SDK="$(xcrun --sdk driverkit --show-sdk-path)"; '
                'xcrun --sdk driverkit clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror '
                '-target arm64-apple-driverkit23.0 -isysroot "$DK_SDK" '
                '-IDriverKit/Shared/include -c DriverKit/Shared/src/USBDriverValidation.cpp -o .tmp/gate01/val_dk.o; '
                'xcrun --sdk macosx clang++ -std=c++20 -Wall -Wextra -Werror '
                '-IDriverKit/Shared/include -c DriverKit/Shared/src/USBDriverValidation.cpp -o .tmp/gate01/val_host.o; '
                'xcrun --sdk macosx clang -std=c11 -Wall -Wextra -Werror -IDriverKit/Shared/include '
                '-x c -fsyntax-only - <<< \'#include "USBDriverConfig.h"\n#include "USBDriverProtocol.h"\nint main(void){return (int)kUSBDriverSelectorCount;}\''
            ),
            depends_on=[],
            input_roots=["DriverKit/Shared"],
        ),
        StageSpec(
            stage_id="02_dext_core_and_userclient",
            prompt_file="02_dext_core_and_userclient.md",
            schema_file="stage_result.schema.json",
            verify_cmd=(
                'set -euo pipefail; rm -rf .tmp/gate02; mkdir -p .tmp/gate02; '
                'DK_SDK="$(xcrun --sdk driverkit --show-sdk-path)"; '
                'DK_FW="$DK_SDK/System/DriverKit/System/Library/Frameworks"; '
                'CF=(-D__IIG=1 -x c++ -std=c++20 -isysroot "$DK_SDK" -iframework "$DK_FW" '
                '-IDriverKit/Shared/include -IDriverKit/Dext -I.tmp/gate02); '
                'xcrun --sdk driverkit iig --def DriverKit/Dext/USBTransportDriver.iig '
                '--header .tmp/gate02/USBTransportDriver.h --impl .tmp/gate02/USBTransportDriver.iig.cpp '
                '--deployment-target 23.0 -- "${CF[@]}"; '
                'xcrun --sdk driverkit iig --def DriverKit/Dext/USBTransportUserClient.iig '
                '--header .tmp/gate02/USBTransportUserClient.h --impl .tmp/gate02/USBTransportUserClient.iig.cpp '
                '--deployment-target 23.0 -- "${CF[@]}"; '
                'for s in DriverKit/Shared/src/USBDriverValidation.cpp '
                '.tmp/gate02/USBTransportDriver.iig.cpp .tmp/gate02/USBTransportUserClient.iig.cpp '
                'DriverKit/Dext/USBTransportDriver.cpp DriverKit/Dext/USBTransportUserClient.cpp; do '
                'xcrun --sdk driverkit clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra '
                '-target arm64-apple-driverkit23.0 -isysroot "$DK_SDK" -iframework "$DK_FW" '
                '-IDriverKit/Shared/include -IDriverKit/Dext -I.tmp/gate02 -c "$s" -o ".tmp/gate02/$(basename "$s").o"; '
                'done; '
                'xcrun --sdk driverkit clang++ -target arm64-apple-driverkit23.0 -isysroot "$DK_SDK" '
                '-F"$DK_FW" -framework DriverKit -framework USBDriverKit '
                '.tmp/gate02/*.o -o .tmp/gate02/com.d435avsr.usbhost.driver; '
                'plutil -lint DriverKit/Dext/Info.plist DriverKit/Dext/USBTransportDriver.entitlements; '
                'echo "=== DEXT OTOOL ==="; otool -L .tmp/gate02/com.d435avsr.usbhost.driver; '
                'if grep "allow-any-userclient-access" DriverKit/Dext/USBTransportDriver.entitlements; then exit 1; else test "$?" -eq 1 || exit 2; fi; '
                'otool -L .tmp/gate02/com.d435avsr.usbhost.driver | '
                "awk 'NR > 1 && index($1, \"/System/DriverKit/\") != 1 { exit 1 }'"
            ),
            depends_on=["01_contracts_and_protocol"],
            input_roots=["DriverKit/Dext", "DriverKit/Shared"],
        ),
        StageSpec(
            stage_id="03_host_app_and_client_sdk",
            prompt_file="03_host_app_and_client_sdk.md",
            schema_file="stage_result.schema.json",
            verify_cmd=(
                'set -euo pipefail; rm -rf .tmp/gate03; mkdir -p .tmp/gate03; '
                'xcrun --sdk macosx clang -target arm64-apple-macos14.0 -std=c11 -Wall -Wextra -Werror '
                '-IDriverKit/Shared/include -IDriverKit/ClientSDK/C/include '
                '-c DriverKit/ClientSDK/C/src/USBDriverClient.c -o .tmp/gate03/USBDriverClient.o; '
                'xcrun --sdk macosx swiftc -target arm64-apple-macos14.0 '
                '-import-objc-header DriverKit/ClientSDK/C/include/USBDriverClient.h '
                '-I DriverKit/Shared/include '
                '-framework IOKit -framework CoreFoundation -framework SystemExtensions -framework AppKit '
                '.tmp/gate03/USBDriverClient.o '
                'DriverKit/ClientSDK/Swift/USBDriverClientSwift.swift '
                'DriverKit/HostApp/SystemExtensionController.swift '
                'DriverKit/HostApp/main.swift '
                '-o .tmp/gate03/USBDriverHost; '
                'plutil -lint DriverKit/HostApp/Info.plist DriverKit/HostApp/HostApp.entitlements; '
                'if grep "allow-any-userclient-access" DriverKit/HostApp/HostApp.entitlements; then exit 1; else test "$?" -eq 1 || exit 2; fi'
            ),
            depends_on=["01_contracts_and_protocol"],
            input_roots=["DriverKit/ClientSDK", "DriverKit/HostApp", "DriverKit/Shared"],
        ),
        StageSpec(
            stage_id="04_packaging_and_signing",
            prompt_file="04_packaging_and_signing.md",
            schema_file="stage_result.schema.json",
            verify_cmd=(
                'set -euo pipefail; '
                'test -x DriverKit/scripts/build_bundle.sh; '
                'DriverKit/scripts/build_bundle.sh; '
                'codesign --verify --deep --strict --verbose=2 DriverKit/build/USBDriverHost.app; '
                'test -f DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver; '
                'test -f DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/Info.plist; '
                'test ! -e DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/Contents; '
                'codesign -d --xml --entitlements - DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext; '
                'codesign -d --xml --entitlements - DriverKit/build/USBDriverHost.app'
            ),
            depends_on=["02_dext_core_and_userclient", "03_host_app_and_client_sdk"],
            input_roots=["DriverKit/scripts", "DriverKit/Makefile", "DriverKit/docs"],
            required_artifacts=[
                "DriverKit/build/USBDriverHost.app/Contents/MacOS/USBDriverHost",
                "DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver",
                "DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/Info.plist",
            ],
            cacheable=False,
        ),
        StageSpec(
            stage_id="05_verification_and_fuzz_suite",
            prompt_file="05_verification_and_fuzz_suite.md",
            schema_file="stage_result.schema.json",
            verify_cmd=(
                'set -euo pipefail; make -C DriverKit test; '
                'DriverKit/Tests/verify_bundle_and_env.sh; '
                'DriverKit/Tests/hardware_acceptance_suite.sh --preflight'
            ),
            depends_on=["04_packaging_and_signing"],
            input_roots=["DriverKit/Tests"],
            cacheable=False,
        ),
        StageSpec(
            stage_id="06_final_review_and_audit",
            prompt_file="06_final_review_and_audit.md",
            schema_file="review_result.schema.json",
            verify_cmd=None,
            is_review=True,
            depends_on=["05_verification_and_fuzz_suite"],
            input_roots=["DriverKit", "tools/dext-orchestrator/orchestrate.py"],
        ),
    ]


def review_checklist_valid(checklist: object) -> bool:
    if not isinstance(checklist, list) or not checklist:
        return False
    covered: set[str] = set()
    for entry in checklist:
        if not isinstance(entry, dict):
            return False
        status = entry.get("status")
        section = entry.get("section")
        if status not in ("pass", "blocked_env"):
            return False
        if not isinstance(section, str) or not section.strip():
            return False
        for m in re.finditer(r"§\s*([1-7])\b", section):
            covered.add(m.group(1))
    return all(sec in covered for sec in REQUIRED_SPEC_SECTIONS)


def accepted_result(stage_id: str, result: object, review: bool = False) -> bool:
    if not isinstance(result, dict):
        return False
    if review:
        return (
            result.get("approved") is True
            and result.get("blocking_issues") == []
            and review_checklist_valid(result.get("spec_checklist"))
        )
    return result.get("stage_id") == stage_id and result.get("status") == "completed"


def _hash_path(h: "hashlib._Hash", root: Path, base: Path) -> None:
    if not root.exists():
        h.update(f"MISSING:{root.relative_to(base)}\n".encode("utf-8"))
        return
    if root.is_file():
        rel = root.relative_to(base).as_posix()
        h.update(f"F:{rel}\n".encode("utf-8"))
        h.update(root.read_bytes())
        h.update(b"\n")
        return
    for p in sorted(root.rglob("*")):
        if not p.is_file():
            continue
        rel_parts = p.relative_to(base).parts
        if "build" in rel_parts or "__pycache__" in rel_parts or "logs" in rel_parts or ".tmp" in rel_parts:
            continue
        if p.name == "state.json":
            continue
        rel = p.relative_to(base).as_posix()
        h.update(f"F:{rel}\n".encode("utf-8"))
        h.update(p.read_bytes())
        h.update(b"\n")


def utc_now() -> str:
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def tail_lines(text: str, max_lines: int = 200) -> str:
    lines = text.splitlines()
    if len(lines) <= max_lines:
        return text
    return "\n".join(lines[-max_lines:])


class Orchestrator:
    def __init__(self, args: argparse.Namespace) -> None:
        self.worktree = Path(args.worktree).resolve()
        self.main_git_dir = Path(args.main_git_dir).resolve()
        self.model = args.model
        self.reasoning_effort = args.reasoning_effort
        self.max_retries = args.max_retries
        self.force = args.force
        self.only_stage = args.only
        self.from_stage = args.from_stage
        self.dry_run = args.dry_run

        self.root = self.worktree / "tools" / "dext-orchestrator"
        self.prompts_dir = self.root / "prompts"
        self.schemas_dir = self.root / "schemas"
        self.logs_dir = self.root / "logs"
        self.state_path = self.root / "state.json"
        self.tmpdir = self.worktree / ".tmp"
        self.stages = build_stages()
        self.stage_map: Dict[str, StageSpec] = {s.stage_id: s for s in self.stages}
        self.state = self._load_state()
        self._state_lock = asyncio.Lock()

    def _load_state(self) -> Dict:
        if self.state_path.exists():
            try:
                return json.loads(self.state_path.read_text(encoding="utf-8"))
            except json.JSONDecodeError:
                pass
        return {"model": self.model, "stages": {}}

    async def _save_state(self) -> None:
        async with self._state_lock:
            self.logs_dir.mkdir(parents=True, exist_ok=True)
            self.state["updated_at"] = utc_now()
            self.state["model"] = self.model
            self.state_path.write_text(json.dumps(self.state, indent=2), encoding="utf-8")

    def _log(self, msg: str) -> None:
        print(f"[{utc_now()}] {msg}", flush=True)

    async def _run_shell_gate(self, stage_id: str, cmd: str, label: str) -> tuple[int, str]:
        env = os.environ.copy()
        self.tmpdir.mkdir(parents=True, exist_ok=True)
        env["TMPDIR"] = str(self.tmpdir)
        log_path = self.logs_dir / f"{stage_id}.{label}.log"
        proc = await asyncio.create_subprocess_shell(
            cmd,
            cwd=str(self.worktree),
            env=env,
            executable="/bin/bash",
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT,
        )
        stdout, _ = await proc.communicate()
        output = stdout.decode("utf-8", errors="replace")
        log_path.write_text(output, encoding="utf-8")
        return proc.returncode or 0, output

    async def _run_codex_worker(
        self,
        stage_id: str,
        prompt: str,
        schema_path: Path,
        attempt: int,
    ) -> tuple[int, Optional[Dict], Path, Path]:
        self.logs_dir.mkdir(parents=True, exist_ok=True)
        self.tmpdir.mkdir(parents=True, exist_ok=True)
        jsonl_path = self.logs_dir / f"{stage_id}.attempt{attempt}.jsonl"
        stderr_path = self.logs_dir / f"{stage_id}.attempt{attempt}.stderr.log"
        last_msg_path = self.logs_dir / f"{stage_id}.attempt{attempt}.last.json"

        last_msg_path.unlink(missing_ok=True)
        cmd = [
            "codex",
            "exec",
            "-m",
            self.model,
            "-c",
            f'model_reasoning_effort="{self.reasoning_effort}"',
            "-C",
            str(self.worktree),
            "--add-dir",
            str(self.main_git_dir),
            "-s",
            "workspace-write",
            "--json",
            "--output-schema",
            str(schema_path),
            "-o",
            str(last_msg_path),
            "-",
        ]

        env = os.environ.copy()
        env["TMPDIR"] = str(self.tmpdir)

        self._log(f"{stage_id}: launching codex ({self.model}, attempt {attempt})")
        proc = await asyncio.create_subprocess_exec(
            *cmd,
            cwd=str(self.worktree),
            env=env,
            stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE,
        )
        assert proc.stdin is not None and proc.stdout is not None and proc.stderr is not None
        stdout, stderr = await proc.communicate(input=prompt.encode("utf-8"))
        jsonl_path.write_bytes(stdout)
        stderr_path.write_bytes(stderr)

        parsed: Optional[Dict] = None
        if last_msg_path.exists():
            try:
                parsed = json.loads(last_msg_path.read_text(encoding="utf-8"))
            except json.JSONDecodeError:
                parsed = None
        rc = proc.returncode or 0
        self._log(f"{stage_id}: codex attempt {attempt} exited with rc={rc}")
        return rc, parsed, jsonl_path, stderr_path

    def compute_stage_fingerprint(self, stage_id: str, memo: Optional[Dict[str, str]] = None) -> str:
        cache = memo if memo is not None else {}
        if stage_id in cache:
            return cache[stage_id]
        stage = self.stage_map[stage_id]
        h = hashlib.sha256()
        h.update(f"stage:{stage.stage_id}\n".encode("utf-8"))
        h.update(f"verify:{stage.verify_cmd or ''}\n".encode("utf-8"))
        for p in (self.prompts_dir / stage.prompt_file, self.schemas_dir / stage.schema_file):
            _hash_path(h, p, self.worktree)
        for dep in stage.depends_on:
            dep_fp = self.compute_stage_fingerprint(dep, cache)
            h.update(f"dep:{dep}:{dep_fp}\n".encode("utf-8"))
        for rel in stage.input_roots:
            _hash_path(h, self.worktree / rel, self.worktree)
        if stage.stage_id == "04_packaging_and_signing":
            for key in PACKAGING_ENV_KEYS:
                h.update(f"env:{key}={os.environ.get(key, '')}\n".encode("utf-8"))
            for rel in stage.required_artifacts:
                _hash_path(h, self.worktree / rel, self.worktree)
        fp = h.hexdigest()
        cache[stage_id] = fp
        return fp

    def _artifacts_present(self, stage: StageSpec) -> bool:
        return all((self.worktree / rel).exists() for rel in stage.required_artifacts)

    def _can_reuse_cached_stage(self, stage: StageSpec, existing: Optional[Dict], current_fp: str) -> bool:
        if self.force or not stage.cacheable or not existing:
            return False
        return (
            existing.get("gate_passed") is True
            and existing.get("codex_rc") == 0
            and existing.get("fingerprint") == current_fp
            and self._artifacts_present(stage)
            and accepted_result(stage.stage_id, existing.get("result"), stage.is_review)
        )

    async def run_stage(self, stage: StageSpec, base_prompt_override: Optional[str] = None) -> Dict:
        current_fp = self.compute_stage_fingerprint(stage.stage_id)
        existing = self.state.get("stages", {}).get(stage.stage_id)
        if base_prompt_override is None and self._can_reuse_cached_stage(stage, existing, current_fp):
            self._log(f"{stage.stage_id}: already completed and gate passed (fingerprint match), skipping")
            return existing  # type: ignore[return-value]

        prompt_path = self.prompts_dir / stage.prompt_file
        schema_path = self.schemas_dir / stage.schema_file
        base_prompt = base_prompt_override if base_prompt_override is not None else prompt_path.read_text(encoding="utf-8")

        if not stage.is_review:
            base_prompt += f"\n\nReturn stage_id {stage.stage_id}."
        prompt = base_prompt
        last_record: Dict = {}
        for attempt in range(1, self.max_retries + 2):
            rc, parsed, jsonl_path, stderr_path = await self._run_codex_worker(
                stage.stage_id, prompt, schema_path, attempt
            )
            record = {
                "stage_id": stage.stage_id,
                "attempt": attempt,
                "timestamp": utc_now(),
                "codex_rc": rc,
                "result": parsed,
                "jsonl_log": str(jsonl_path),
                "stderr_log": str(stderr_path),
                "fingerprint": current_fp,
                "gate_passed": False,
            }
            record["worker_succeeded"] = rc == 0 and isinstance(parsed, dict)
            if not record["worker_succeeded"]:
                err_text = stderr_path.read_text(encoding="utf-8", errors="replace")
                record["error"] = f"codex failed (rc={rc}): {tail_lines(err_text, 60)}"
                last_record = record
                if attempt <= self.max_retries:
                    prompt = (
                        f"{base_prompt}\n\n"
                        f"## Retry Context (previous attempt exited rc={rc})\n"
                        f"Ensure you finish by outputting valid JSON matching the schema.\n"
                        f"```\n{tail_lines(err_text, 100)}\n```\n"
                    )
                    continue
                break

            if stage.is_review:
                record["gate_passed"] = accepted_result(stage.stage_id, parsed, True)
                record["fingerprint"] = self.compute_stage_fingerprint(stage.stage_id)
                last_record = record
                break
            if not accepted_result(stage.stage_id, parsed):
                record["error"] = (
                    f"Expected completed result for {stage.stage_id}, "
                    f"got {parsed.get('stage_id')} ({parsed.get('status')})"
                )
                last_record = record
                prompt = f"{base_prompt}\n\n{record['error']}"
                continue

            if stage.verify_cmd:
                self._log(f"{stage.stage_id}: running host verification gate")
                gate_rc, gate_out = await self._run_shell_gate(
                    stage.stage_id, stage.verify_cmd, f"gate_attempt{attempt}"
                )
                record["gate_rc"] = gate_rc
                record["gate_log"] = str(self.logs_dir / f"{stage.stage_id}.gate_attempt{attempt}.log")
                if gate_rc == 0:
                    record["gate_passed"] = True
                    record["fingerprint"] = self.compute_stage_fingerprint(stage.stage_id)
                    last_record = record
                    self._log(f"{stage.stage_id}: gate PASSED")
                    break
                self._log(f"{stage.stage_id}: gate FAILED (rc={gate_rc})")
                record["error"] = f"gate failed (rc={gate_rc})"
                last_record = record
                if attempt <= self.max_retries:
                    prompt = (
                        f"{base_prompt}\n\n"
                        f"## Authoritative Verification Gate Failed (attempt {attempt}, rc={gate_rc})\n"
                        f"Fix every issue below while staying strictly within your owned files:\n"
                        f"```\n{tail_lines(gate_out, 200)}\n```\n"
                    )
                    continue
                break
            else:
                record["gate_passed"] = True
                record["fingerprint"] = self.compute_stage_fingerprint(stage.stage_id)
                last_record = record
                break

        async with self._state_lock:
            self.state.setdefault("stages", {})[stage.stage_id] = last_record
        await self._save_state()

        if stage.is_review and last_record.get("worker_succeeded"):
            return last_record
        if not last_record.get("gate_passed"):
            raise RuntimeError(f"Stage {stage.stage_id} failed: {last_record.get('error', 'unknown error')}")
        return last_record

    async def run_remediation(self, review_result: Dict) -> None:
        blocking = review_result.get("blocking_issues", [])
        if not blocking:
            return
        self._log(f"06b_remediation: addressing {len(blocking)} blocking issue(s)")
        issues_md = "\n".join(
            f"- **[{b['severity']}]** `{b['file']}`: {b['description']}\n  - Fix guidance: {b['fix_guidance']}"
            for b in blocking
        )
        remediation_prompt = (
            "# Stage 06b: Automated Review Remediation\n\n"
            "You are fixing blocking issues identified by the Stage 06 audit in "
            f"`{self.worktree}`.\n"
            "Follow `AGENTS.md` strictly: no performative labels, no allow-any-userclient-access, "
            "no filler tests. Touch only files required to fix these issues.\n\n"
            "## Blocking Issues\n"
            f"{issues_md}\n\n"
            "Apply minimal, clean fixes and verify affected builds/tests compile cleanly.\n"
        )
        stage_schema = self.schemas_dir / "stage_result.schema.json"
        rc, parsed, jsonl_path, stderr_path = await self._run_codex_worker(
            "06b_remediation", remediation_prompt + "\nReturn stage_id 06b_remediation.", stage_schema, 1
        )
        passed = rc == 0 and accepted_result("06b_remediation", parsed)
        async with self._state_lock:
            self.state.setdefault("stages", {})["06b_remediation"] = {
                "stage_id": "06b_remediation",
                "timestamp": utc_now(),
                "codex_rc": rc,
                "result": parsed,
                "jsonl_log": str(jsonl_path),
                "stderr_log": str(stderr_path),
                "worker_succeeded": rc == 0 and isinstance(parsed, dict),
                "gate_passed": passed,
            }
        await self._save_state()
        if not passed:
            raise RuntimeError(f"06b_remediation failed (rc={rc})")

    def _validate_dry_run(self) -> int:
        missing = []
        for s in self.stages:
            p = self.prompts_dir / s.prompt_file
            sc = self.schemas_dir / s.schema_file
            if not p.exists():
                missing.append(str(p))
            if not sc.exists():
                missing.append(str(sc))
            else:
                json.loads(sc.read_text(encoding="utf-8"))
        if missing:
            print("Missing files:", missing, file=sys.stderr)
            return 1
        print(f"Dry-run OK: {len(self.stages)} stages validated for worktree {self.worktree}")
        print(f"Model: {self.model} (reasoning_effort={self.reasoning_effort})")
        print("DAG Waves:")
        print("  Wave 1: 01_contracts_and_protocol")
        print("  Wave 2 (parallel): 02_dext_core_and_userclient, 03_host_app_and_client_sdk")
        print("  Wave 3: 04_packaging_and_signing")
        print("  Wave 4: 05_verification_and_fuzz_suite")
        print("  Wave 5: 06_final_review_and_audit (with optional 06b_remediation + re-verify)")
        return 0

    def _selected_stage_ids(self) -> set[str]:
        if self.only_stage:
            if self.only_stage not in self.stage_map:
                raise SystemExit(f"Unknown stage: {self.only_stage}")
            return {self.only_stage}
        order = [s.stage_id for s in self.stages]
        if self.from_stage:
            if self.from_stage not in self.stage_map:
                raise SystemExit(f"Unknown stage: {self.from_stage}")
            idx = order.index(self.from_stage)
            return set(order[idx:])
        return set(order)

    async def execute(self) -> int:
        if self.dry_run:
            return self._validate_dry_run()

        selected = self._selected_stage_ids()
        waves = [
            ["01_contracts_and_protocol"],
            ["02_dext_core_and_userclient", "03_host_app_and_client_sdk"],
            ["04_packaging_and_signing"],
            ["05_verification_and_fuzz_suite"],
            ["06_final_review_and_audit"],
        ]

        for wave in waves:
            active = [self.stage_map[sid] for sid in wave if sid in selected]
            if not active:
                continue
            self._log(f"=== Starting Wave: {[s.stage_id for s in active]} ===")
            if len(active) == 1:
                rec = await self.run_stage(active[0])
                if active[0].is_review:
                    if not await self._handle_review(rec):
                        return 1
            else:
                await asyncio.gather(*(self.run_stage(s) for s in active))

        self._log("All requested stages completed.")
        return 0

    async def _handle_review(self, review_rec: Dict) -> bool:
        result = review_rec.get("result") or {}
        if review_rec["gate_passed"]:
            self._log("06_final_review_and_audit: APPROVED")
            return True
        blocking = result.get("blocking_issues") or []
        self._log(f"06_final_review_and_audit: NOT APPROVED ({len(blocking)} blocking issue(s))")
        if not blocking or self.only_stage:
            return False

        await self.run_remediation(result)
        # Re-run all authoritative verification gates including Stage 01
        fp_cache: Dict[str, str] = {}
        for sid in POST_REMEDIATION_GATES:
            spec = self.stage_map[sid]
            if spec.verify_cmd:
                self._log(f"post-remediation gate: {sid}")
                rc, out = await self._run_shell_gate(sid, spec.verify_cmd, "post_remediation_gate")
                if rc != 0:
                    raise RuntimeError(f"Post-remediation gate failed for {sid} (rc={rc}):\n{tail_lines(out, 120)}")
                fp = self.compute_stage_fingerprint(sid, fp_cache)
                async with self._state_lock:
                    st = self.state.setdefault("stages", {}).setdefault(sid, {"stage_id": sid})
                    st["fingerprint"] = fp
                    st["gate_passed"] = True
                    st["gate_rc"] = 0
                await self._save_state()

        # Re-run review once
        prev_force = self.force
        self.force = True
        try:
            review2 = await self.run_stage(self.stage_map["06_final_review_and_audit"])
        finally:
            self.force = prev_force
        if review2["gate_passed"]:
            self._log("06_final_review_and_audit (pass 2): APPROVED")
            return True
        self._log("06_final_review_and_audit (pass 2): still has blocking issues; see logs/state.json")
        return False


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Orchestrate USBDriverKit .dext build using Codex gpt-6.3-astra workers.")
    p.add_argument("--worktree", default="/Volumes/T5/wt/usb-driverkit-dext")
    p.add_argument("--main-git-dir", default="/Volumes/T5/repos/d435-avsr-spike/.git")
    p.add_argument("--model", default="gpt-6.3-astra")
    p.add_argument("--reasoning-effort", default="high")
    p.add_argument("--max-retries", type=int, default=2)
    p.add_argument("--from", dest="from_stage", default=None)
    p.add_argument("--only", default=None)
    p.add_argument("--force", action="store_true")
    p.add_argument("--dry-run", action="store_true")
    return p.parse_args()


def main() -> int:
    orch = Orchestrator(parse_args())
    return asyncio.run(orch.execute())


if __name__ == "__main__":
    raise SystemExit(main())
