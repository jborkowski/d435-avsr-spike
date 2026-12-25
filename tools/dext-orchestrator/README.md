# USBDriverKit `.dext` Codex Orchestration Workflow

Resumable DAG orchestrator driving `codex exec -m gpt-6.3-astra` workers to build, package, sign, test, fuzz, and audit the macOS USBDriverKit extension and host app inside `/Volumes/T5/wt/usb-driverkit-dext`. Clients connect unprivileged through `IOUserClient`; installing `/Applications/USBDriverHost.app` and enabling extension activation require administrative approval.

## Pipeline Topology

1. **Wave 1 (serial):** `01_contracts_and_protocol` — shared config, C/C++20 ABI protocol, and DriverKit/host-compatible validation + lock-free SPSC ring buffer.
2. **Wave 2 (parallel):**
   - `02_dext_core_and_userclient` — `USBTransportDriver` (`.iig`/`.cpp`), `USBTransportUserClient`, `Info.plist`, Restricted `.entitlements`.
   - `03_host_app_and_client_sdk` — unprivileged C/Swift Client SDK, `OSSystemExtensionManager` Host App, `Info.plist`, Restricted `.entitlements`.
3. **Wave 3 (serial):** `04_packaging_and_signing` — `build_bundle.sh`, `Makefile`, `ACTIVATION_AND_SIGNING.md`.
4. **Wave 4 (serial):** `05_verification_and_fuzz_suite` — ASan/UBSan protocol & ring-buffer stress tests, 100k+ `ExternalMethod` fuzzer, bundle/entitlement/linkage verifier, hardware acceptance suite (`--preflight` + live modes).
5. **Wave 5 (serial + auto-remediation):** `06_final_review_and_audit` — fresh `gpt-6.3-astra` code/security audit with automatic remediation pass (`06b_remediation`), full gate re-run, and second review pass if blocking issues are found.

## Usage

```bash
python3 tools/dext-orchestrator/orchestrate.py --dry-run
python3 tools/dext-orchestrator/orchestrate.py
python3 tools/dext-orchestrator/orchestrate.py --from 04_packaging_and_signing
python3 tools/dext-orchestrator/orchestrate.py --only 06_final_review_and_audit --force
```

## Logs & State (gitignored)

- `tools/dext-orchestrator/state.json` — resumable per-stage status, exit codes, and structured JSON outputs.
- `tools/dext-orchestrator/logs/` — raw Codex JSONL transcripts, stderr logs, and authoritative gate outputs.
