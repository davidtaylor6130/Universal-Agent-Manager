#!/usr/bin/env python3
"""Check platform-only Computer Use code on any computer: the Windows element walk with stand-in COM types, and the listed keys."""

from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
WINDOWS = (ROOT / "src/computer_use/computer_use_platform_windows.cpp").read_text()
MACOS = (ROOT / "src/computer_use/computer_use_platform_macos.mm").read_text()
SERVER = (ROOT / "src/computer_use/computer_use_mcp_server.cpp").read_text()


HARNESS = r'''#include "computer_use/computer_use_platform.h"

#include <algorithm>
#include <iostream>

using BOOL = int;
using HRESULT = long;
using BSTR = const char*;
constexpr BOOL TRUE = 1;
constexpr BOOL FALSE = 0;
struct RECT { long left, top, right, bottom; };
static bool FAILED(HRESULT result) { return result < 0; }
static std::string BstrText(BSTR value) { return value == nullptr ? "" : value; }

/// One element of the pretend window. Every pointer handed out must be released again.
struct IUIAutomationElement
{
    std::vector<IUIAutomationElement> children;
    IUIAutomationElement* next = nullptr;
    static inline int held = 0;
    void Release() { --held; }
    HRESULT get_CurrentIsOffscreen(BOOL* value) { *value = FALSE; return 0; }
    HRESULT get_CurrentIsEnabled(BOOL* value) { *value = TRUE; return 0; }
    HRESULT get_CurrentBoundingRectangle(RECT* value) { *value = {0, 0, 10, 10}; return 0; }
    HRESULT get_CurrentLocalizedControlType(BSTR* value) { *value = "button"; return 0; }
    HRESULT get_CurrentName(BSTR* value) { *value = "Save"; return 0; }
};
struct IUIAutomationTreeWalker
{
    bool fail_children = false;
    bool fail_siblings = false;
    HRESULT GetFirstChildElement(IUIAutomationElement* element, IUIAutomationElement** child)
    {
        if (fail_children) return -1;
        *child = element->children.empty() ? nullptr : &element->children.front();
        IUIAutomationElement::held += *child != nullptr;
        return 0;
    }
    HRESULT GetNextSiblingElement(IUIAutomationElement* element, IUIAutomationElement** next)
    {
        if (fail_siblings) return -1;
        *next = element->next;
        IUIAutomationElement::held += *next != nullptr;
        return 0;
    }
};
namespace uam::computer_use
{
WALK
}

static IUIAutomationElement Window(int children)
{
    IUIAutomationElement root;
    root.children.resize(static_cast<std::size_t>(children));
    for (std::size_t index = 1; index < root.children.size(); ++index) root.children[index - 1].next = &root.children[index];
    return root;
}

static bool Check(const char* name, IUIAutomationTreeWalker walker, IUIAutomationElement& root, std::size_t expected, bool expected_truncated)
{
    std::vector<uam::computer_use::Element> elements;
    bool truncated = false;
    uam::computer_use::AppendAutomationElements(&walker, &root, RECT{0, 0, 100, 100}, elements, 0, truncated);
    const bool ok = elements.size() == expected && truncated == expected_truncated && IUIAutomationElement::held == 0;
    if (!ok) std::cerr << name << ": " << elements.size() << " elements, truncated " << truncated << ", unreleased " << IUIAutomationElement::held << "\n";
    return ok;
}

int main()
{
    bool ok = true;
    IUIAutomationElement full = Window(199);
    ok &= Check("a window that exactly fits is complete", {}, full, 200, false);
    IUIAutomationElement crowded = Window(200);
    ok &= Check("one element too many is reported", {}, crowded, 200, true);
    IUIAutomationElement deep;
    for (int level = 0; level < 13; ++level) { IUIAutomationElement parent; parent.children = {deep}; deep = parent; }
    ok &= Check("elements below the depth limit are reported", {}, deep, 13, true);
    IUIAutomationElement shallow = deep.children.front();
    ok &= Check("the deepest listed level is complete", {}, shallow, 13, false);
    IUIAutomationElement pair = Window(2);
    ok &= Check("unreadable children are reported", {true, false}, pair, 1, true);
    ok &= Check("unreadable siblings are reported", {false, true}, pair, 2, true);
    return ok ? 0 : 1;
}
'''


def section(source: str, start_marker: str, end_marker: str) -> str:
    start = source.index(start_marker)
    return source[start : source.index(end_marker, start)]


def check_listed_keys() -> bool:
    """The agent learns which keys work only from the tool description, so it has to name every one of them."""
    macos_text, windows_text = re.findall(r'kSupportedKeys = "([^"]+)"', SERVER)
    ok = True
    for platform, table, text in (
        ("macOS", section(MACOS, "std::unordered_map<std::string, CGKeyCode> codes = {", "};"), macos_text),
        ("Windows", section(WINDOWS, "std::unordered_map<std::string, WORD> named = {", "};"), windows_text),
    ):
        keys = {key for key in re.findall(r'\{"([a-z0-9]+)",', table) if len(key) > 1}
        missing = sorted(keys - set(re.findall(r"[a-z]+", text)))
        if not keys or missing:
            print(f"the {platform} key list leaves out: {', '.join(missing)}", file=sys.stderr)
            ok = False
    return ok


def main() -> int:
    compiler = shutil.which("clang++") or shutil.which("c++")
    if compiler is None:
        print("no C++ compiler found", file=sys.stderr)
        return 2
    walk = section(WINDOWS, "\t\tvoid AppendAutomationElements(", "\t\tstd::vector<Element> AccessibilityElements(")
    with tempfile.TemporaryDirectory(prefix="uam-platform-") as directory:
        source = pathlib.Path(directory) / "check.cpp"
        binary = pathlib.Path(directory) / "check"
        source.write_text(HARNESS.replace("WALK", walk))
        subprocess.run([compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src"), str(source), "-o", str(binary)], check=True)
        walked = subprocess.run([str(binary)]).returncode == 0
    return 0 if check_listed_keys() and walked else 1


if __name__ == "__main__":
    raise SystemExit(main())
