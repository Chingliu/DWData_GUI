#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
"""Positive and negative contract tests for log and DiagnosticsSink event discovery."""
from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parents[2] / "tools" / "check_log_events.py"
spec = importlib.util.spec_from_file_location("check_log_events", TOOL)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)


def events_with_required(keys):
    """构造声明了 required_kv 的目录（样板数据，不是被测内容）。"""
    return [
        {"event": "sample.event", "category": "io", "channel": "log",
         "owner_layer": "platform", "since": "test", "required_kv": keys},
        {"event": "diag.ok", "category": "diag", "channel": "diag",
         "owner_layer": "application", "since": "test"},
    ]


class LogEventGateTest(unittest.TestCase):
    def make_root(self, source: str, events=None) -> Path:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        (root / "src").mkdir()
        (root / "ops").mkdir()
        (root / "src" / "sample.cpp").write_text(source, encoding="utf-8")
        catalog_events = events if events is not None else [
            {"event": "sample.event", "category": "io", "channel": "log",
             "owner_layer": "platform", "since": "test"},
            {"event": "diag.ok", "category": "diag", "channel": "diag",
             "owner_layer": "application", "since": "test"},
        ]
        (root / "ops" / "log-events.json").write_text(json.dumps({
            "schema": {"categories": ["app", "io", "diag"], "channels": ["log", "diag"]},
            "events": catalog_events,
        }), encoding="utf-8")
        return root

    def test_registered_literal_and_diagnostic_codes_pass(self):
        root = self.make_root(
            'dva::log::write(level::info, "io", "sample.event", "message");\n'
            'dva::log::write_channel(channel::diag, level::warn, "diag", "diag.ok", "detail");\n'
            'diag->note(subject.c_str(), "diag.ok", "detail", -1);\n'
        )
        self.assertEqual(gate.check(root), [])

    def test_conditional_diagnostic_codes_are_both_registered(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x");\n'
            'diag.note(subject.c_str(), failed ? "diag.failed" : "diag.completed", "x", -1);',
            [
                {"event": "sample.event", "category": "io", "channel": "log",
                 "owner_layer": "platform", "since": "test"},
                {"event": "diag.failed", "category": "diag", "channel": "diag",
                 "owner_layer": "application", "since": "test"},
                {"event": "diag.completed", "category": "diag", "channel": "diag",
                 "owner_layer": "application", "since": "test"},
            ],
        )
        self.assertEqual(gate.check(root), [])

    def test_finite_engine_status_mapping_is_scanned(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x");\n'
            'EngineStatusMapping{ false, "diag.mapped_failure" };\n'
            'diag.note(subject.c_str(), mapping.code, "x", -1);',
            [
                {"event": "sample.event", "category": "io", "channel": "log",
                 "owner_layer": "platform", "since": "test"},
                {"event": "diag.mapped_failure", "category": "diag", "channel": "diag",
                 "owner_layer": "application", "since": "test"},
            ],
        )
        self.assertEqual(gate.check(root), [])

    def test_unregistered_literal_log_event_fails(self):
        root = self.make_root('log::write(level, "io", "missing.event", "x");\n'
                              'diag.note("unit", "diag.ok", "x", -1);')
        self.assertTrue(any("not registered" in e for e in gate.check(root)))

    def test_unregistered_diagnosticsink_code_fails(self):
        root = self.make_root('log::write(level, "io", "sample.event", "x");\n'
                              'diag->note(subject.c_str(), "diag.missing", "x", -1);')
        self.assertTrue(any("DiagnosticsSink code 'diag.missing' is not registered" in e
                            for e in gate.check(root)))

    def test_diagnosticsink_code_must_be_diag_channel(self):
        events = [
            {"event": "sample.event", "category": "io", "channel": "log",
             "owner_layer": "platform", "since": "test"},
            {"event": "diag.ok", "category": "io", "channel": "log",
             "owner_layer": "application", "since": "test"},
        ]
        root = self.make_root('log::write(level, "io", "sample.event", "x");\n'
                              'diag.note("unit", "diag.ok", "x", -1);', events)
        self.assertTrue(any("must be catalogued with category=diag, channel=diag" in e
                            for e in gate.check(root)))

    def test_non_literal_diagnosticsink_code_fails(self):
        root = self.make_root('log::write(level, "io", "sample.event", "x");\n'
                              'diag.note("unit", code, "x", -1);')
        self.assertTrue(any("code must be a string literal" in e for e in gate.check(root)))

    def test_log_category_mismatch_fails(self):
        root = self.make_root('log::write(level, "app", "sample.event", "x");\n'
                              'diag.note("unit", "diag.ok", "x", -1);')
        self.assertTrue(any("differs from catalog" in e for e in gate.check(root)))


    # ---------------------------------------------------------- required_kv
    # v1.2-ADR-LOG-003 / S1：门禁只能证明**字面量** kv 键。下列负向用例同时
    # 断言「错误信息写明了边界」，防止把「检查不了」伪装成「检查通过」。

    def test_required_kv_literal_keys_pass(self):
        root = self.make_root(
            'log::write(level::info, "io", "sample.event", "x",\n'
            '    dva::log::kv_int("channel", 1),\n'
            '    dva::log::kv_int("n", 50000));\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required(["channel", "n"]),
        )
        self.assertEqual(gate.check(root), [])

    def test_required_kv_missing_key_fails(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x", dva::log::kv_int("channel", 1));\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required(["channel", "n"]),
        )
        errors = gate.check(root)
        self.assertTrue(any("missing required_kv" in e and "'n'" in e for e in errors), errors)

    def test_required_kv_external_array_fails(self):
        root = self.make_root(
            'const dva::log::kv kvs[] = { dva::log::kv_int("channel", 1) };\n'
            'log::write(level, "io", "sample.event", "x", kvs, 1);\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required(["channel", "n"]),
        )
        errors = gate.check(root)
        self.assertTrue(any("no literal kv_* keys" in e and "literal keys" in e
                            for e in errors), errors)

    def test_required_kv_dynamic_key_fails(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x", dva::log::kv_text(key_name, value));\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required(["channel", "n"]),
        )
        errors = gate.check(root)
        self.assertTrue(any("key is not a string literal" in e and "literal keys" in e
                            for e in errors), errors)

    def test_event_without_required_kv_is_not_checked(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x", nullptr, 0);\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
        )
        self.assertEqual(gate.check(root), [])

    def test_call_body_ignores_brackets_in_strings_and_comments(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "20log10(2|FFT|/N)", /* ) */\n'
            '    dva::log::kv_text("op", "spectrum.bode"), // ) in a comment\n'
            '    dva::log::kv_int("n", 1));\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required(["op", "n"]),
        )
        self.assertEqual(gate.check(root), [])

    def test_required_kv_must_be_list_of_strings(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x");\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required("channel"),
        )
        self.assertTrue(any("required_kv must be a list" in e for e in gate.check(root)))

    def test_required_kv_rejects_duplicate_keys(self):
        root = self.make_root(
            'log::write(level, "io", "sample.event", "x");\n'
            'diag.note("unit", "diag.ok", "x", -1);\n',
            events_with_required(["n", "n"]),
        )
        self.assertTrue(any("duplicate keys" in e for e in gate.check(root)))


if __name__ == "__main__":
    unittest.main()
