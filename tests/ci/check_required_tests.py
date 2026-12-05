#!/usr/bin/env python3
"""Fail unless every named test ran and passed (not skipped, not missing).

    check_required_tests.py <ctest-junit.xml> <test-name>...

ctest counts an exit-77 skip as success and says nothing when a test is not
registered at all, so a regression test can stop guarding its bug without CI
going red. Run ctest with --output-junit <file> and list the tests here.
"""
import sys
import xml.etree.ElementTree as ET


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cases = {}
    for tc in ET.parse(sys.argv[1]).getroot().iter("testcase"):
        st = tc.get("status", "")
        if tc.find("skipped") is not None:
            st = "skipped"
        if tc.find("failure") is not None:
            st = "failed"
        cases[tc.get("name")] = st
    bad = 0
    for name in sys.argv[2:]:
        st = cases.get(name, "missing")
        ok = st == "run"
        bad += not ok
        print(f"  {name:<45} {'ran' if ok else st.upper()}")
    if bad:
        print(f"{bad} required regression test(s) did not run and pass")
        return 1
    print(f"OK: all {len(sys.argv) - 2} required regression tests ran and passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
