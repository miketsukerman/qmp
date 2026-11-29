# SPDX-License-Identifier: Apache-2.0
"""Generated output must compile as C11 (-Wpedantic) and C++17 with -Werror."""

from __future__ import annotations

from pathlib import Path

import pytest

from .conftest import GenResult, compile_check, compiler, write_outputs

COMPILERS = [c for c in ("gcc", "clang", "cc") if compiler(c)]


@pytest.mark.skipif(not COMPILERS, reason="no C compiler on PATH")
@pytest.mark.parametrize("cc", COMPILERS)
@pytest.mark.parametrize("lang", ["c", "c++"])
def test_generated_code_compiles(joint: GenResult, tmp_path: Path, cc: str, lang: str) -> None:
    write_outputs(joint, tmp_path)
    compile_check(tmp_path, tmp_path / "joint.qmp.c", lang, cc)


@pytest.mark.skipif(not COMPILERS, reason="no C compiler on PATH")
@pytest.mark.parametrize("cc", COMPILERS)
def test_generated_cpp_wrappers_compile(joint: GenResult, tmp_path: Path, cc: str) -> None:
    """joint.qmp.hpp is self-contained C++17 and a skeleton can be derived from it."""
    write_outputs(joint, tmp_path)
    user = tmp_path / "user.cpp"
    user.write_text(
        '#include "joint.qmp.hpp"\n'
        "namespace j = demo::joint::v1;\n"
        "struct Impl final : j::JointSkeleton {\n"
        "    qmp::Status SetTarget(qmp::Request &, const j::SetTargetRequest &,\n"
        "                          j::SetTargetReply &) override { return qmp::Status::ok(); }\n"
        "    void Stop(const qmp::RequestInfo &) override {}\n"
        "    qmp::Status GetState(qmp::Request &, j::JointState &) override {\n"
        "        return qmp::Status::app(1);\n"
        "    }\n"
        "    qmp::Status Burn(qmp::Request &, const j::BurnRequest &, j::BurnReply &) override {\n"
        "        return qmp::Status::deferred();\n"
        "    }\n"
        "};\n"
        "int main() {\n"
        "    j::JointProxy proxy;\n"
        "    Impl impl;\n"
        "    qmp::Server server;\n"
        "    (void)impl.registerOn(server);\n"
        "    return proxy.GetState().err();\n"
        "}\n"
    )
    compile_check(tmp_path, user, "c++", cc)


def test_cpp_wrappers_alias_the_c_structs(joint: GenResult) -> None:
    hpp = joint.files["joint.qmp.hpp"]
    assert "namespace demo::joint::v1 {" in hpp
    assert "using JointState = ::demo_joint_v1_JointState;" in hpp
    assert "class JointProxy : public qmp::Client {" in hpp
    assert "class JointSkeleton {" in hpp
    assert "qmp::Result<JointState> GetState(qmp::CallOptions opts = {}) noexcept {" in hpp
    assert "virtual void Stop(const qmp::RequestInfo &info) = 0;" in hpp
    assert "using StateChangedSubscription = qmp::Subscription<JointState>;" in hpp
