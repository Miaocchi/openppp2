import tempfile
import unittest
from pathlib import Path

from tools import check_include_boundaries


class IncludeBoundariesTests(unittest.TestCase):
    def fixture(self, files: dict[str, str]) -> Path:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        for relative, contents in files.items():
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents, encoding="utf-8")
        return root

    def assert_violation(
        self,
        root: Path,
        expected: str,
        stdafx_baseline: int = check_include_boundaries.STDAFX_BASELINE,
    ) -> None:
        violations, _ = check_include_boundaries.check_repository(
            root, stdafx_baseline=stdafx_baseline
        )
        self.assertTrue(
            any(expected in violation for violation in violations),
            f"missing {expected!r} in {violations!r}",
        )

    def test_clean_fixture_passes(self) -> None:
        root = self.fixture(
            {
                "ppp/app/client/Good.h": "#pragma once\n#include <string>\n",
                "ppp/threading/Executors.cpp": "#include <ppp/threading/Executors.h>\n",
                "ppp/transmissions/Tx.cpp": "#include <ppp/transmissions/ITransmission.h>\n",
            }
        )
        violations, count = check_include_boundaries.check_repository(root, stdafx_baseline=0)
        self.assertEqual([], violations)
        self.assertEqual(0, count)

    def test_client_cannot_include_server(self) -> None:
        root = self.fixture(
            {"ppp/app/client/Bad.cpp": "#include <ppp/app/server/VirtualEthernetSwitcher.h>\n"}
        )
        self.assert_violation(root, "client must not include <ppp/app/server/...>")

    def test_threading_cannot_include_app_or_netstack(self) -> None:
        for header in (
            "<ppp/app/client/Foo.h>",
            "<ppp/ethernet/Bar.h>",
            "<ppp/net/asio/vdns/Baz.h>",
            "<common/libtcpip/netstack.h>",
        ):
            root = self.fixture({"ppp/threading/Bad.h": f"#include {header}\n"})
            self.assert_violation(root, "threading layer must not include")

    def test_transmissions_cannot_include_client(self) -> None:
        root = self.fixture(
            {"ppp/transmissions/Bad.cpp": "#include <ppp/app/client/VEthernetExchanger.h>\n"}
        )
        self.assert_violation(root, "transmissions must not include <ppp/app/client/...>")

    def test_app_internal_cannot_include_switchers(self) -> None:
        root = self.fixture(
            {
                "ppp/app/PppApplicationInternal.h": (
                    "#include <ppp/app/client/VEthernetNetworkSwitcher.h>\n"
                )
            }
        )
        self.assert_violation(root, "PppApplicationInternal.h must not include")

    def test_facade_views_cannot_pull_heavy_deps(self) -> None:
        root = self.fixture(
            {"ppp/facade/views/View.h": "#include <ppp/configurations/AppConfiguration.h>\n"}
        )
        self.assert_violation(root, "facade views must not pull")

    def test_stdafx_ceiling_is_enforced(self) -> None:
        root = self.fixture(
            {
                "ppp/a/A.h": "#include <ppp/stdafx.h>\n",
                "ppp/b/B.h": "#include <ppp/stdafx.h>\n",
            }
        )
        violations_ok, count = check_include_boundaries.check_repository(root, stdafx_baseline=2)
        self.assertEqual([], violations_ok)
        self.assertEqual(2, count)
        self.assert_violation(root, "stdafx in ppp/**/*.h increased", stdafx_baseline=1)


if __name__ == "__main__":
    unittest.main()
