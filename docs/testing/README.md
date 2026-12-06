# Testing Evidence
> Status: Current
> Type: Navigation
> Last verified: 2026-12-06
> Parent index: [Development](../development/README.md) · **Chinese:** [测试记录索引](README_CN.md)

This directory holds verification records, acceptance checklists, and dated test investigations. For test suite selection, commands, and build boundaries, see [Testing](../development/TESTING.md).

## Acceptance and verification records

| Page | Scope | Status / language |
|---|---|---|
| [Desktop GUI verification](DESKTOP_GUI.md) | Automated desktop frontend/Rust checks, isolated native commands, and outstanding live Windows GUI acceptance | Active record · English |
| [DNS and routing policy Linux live verification](DNS_ROUTING_POLICY_LINUX_LIVE_CN.md) | Linux live-host CLI, DNS, and split-routing acceptance checks (2026-10-07) | Partial acceptance · Chinese |
| [Multipath implementation and acceptance](MULTIPATH_ACCEPTANCE_CN.md) | Experimental multipath estimator, pool gain, isolated network matrix, and production-fault gate checklist | Acceptance checklist · Chinese |

## Historical investigation notes

- [spinlock_test timeout investigation (2026-10-30)](SPINLOCK_TIMEOUT_CN.md) — Historical 2026-10-30 investigation note explaining contention behavior and concurrency limits in `spinlock_test` (Chinese).
