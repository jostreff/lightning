#!/usr/bin/env python3
"""Every repo-pinned Rust toolchain must satisfy matrix-sdk's MSRV.

Stdlib-only source contract, like the other py-* contracts.
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(relative):
    return (ROOT / relative).read_text(encoding="utf-8")


def version(text):
    parts = [int(part) for part in text.split(".")]
    return tuple(parts + [0] * (3 - len(parts)))


def matrix_sdk_msrv():
    manifests = sorted((ROOT / "rust/patched").glob("matrix-sdk-*/Cargo.toml"))
    assert manifests, "no patched matrix-sdk Cargo.toml found"
    declared = []
    for manifest in manifests:
        match = re.search(r'^rust-version\s*=\s*"([^"]+)"',
                          manifest.read_text(encoding="utf-8"), re.MULTILINE)
        assert match, f"{manifest.relative_to(ROOT)} declares no rust-version"
        declared.append(match.group(1))
    return max(declared, key=version)


def pinned_toolchains():
    ci = read(".gitlab-ci.yml")
    lane = read(".gitlab/packages.yml")
    flatpak = read("packaging-ci/packaging/flatpak/org.lightning_matrix.Lightning.yaml.in")
    dockerfile = read("packaging-ci/packaging/windows/Dockerfile")
    build_windows = read("packaging-ci/scripts/build-windows.sh")
    return {
        ".gitlab-ci.yml RUST_TOOLCHAIN":
            re.findall(r'RUST_TOOLCHAIN:\s*"([^"]+)"', ci),
        ".gitlab/packages.yml RUST_TOOLCHAIN":
            re.findall(r'RUST_TOOLCHAIN:\s*"([^"]+)"', lane),
        "flatpak manifest --default-toolchain":
            re.findall(r"--default-toolchain\s+([0-9][0-9.]*)", flatpak),
        "windows Dockerfile RUST_TOOLCHAIN":
            re.findall(r"^ARG RUST_TOOLCHAIN=([0-9][0-9.]*)", dockerfile, re.MULTILINE),
        "build-windows.sh rust_version":
            re.findall(r'rust_version:"([^"]+)"', build_windows),
        "windows builder image tag":
            re.findall(r"lightning-windows-builder:[^\s'\"]*?-rust([0-9]+\.[0-9]+\.[0-9]+)-v[0-9]+", ci),
        ".gitlab/packages.yml windows-builder label":
            re.findall(r"/windows-builder@sha256:[0-9a-f]{64}\s+#\s*\S*-rust([0-9]+\.[0-9]+\.[0-9]+)-v[0-9]+", lane),
    }


def lane_windows_digests():
    return re.findall(r"/windows-builder@sha256:([0-9a-f]{64})\s+#",
                      read(".gitlab/packages.yml"))


class RustToolchainPinsContract(unittest.TestCase):
    def test_every_pinned_toolchain_satisfies_matrix_sdk_msrv(self):
        msrv = version(matrix_sdk_msrv())
        for where, pins in pinned_toolchains().items():
            self.assertTrue(pins, f"no toolchain pin found in {where}")
            for pin in pins:
                self.assertGreaterEqual(
                    version(pin), msrv,
                    f"{where} pins rustc {pin}, below matrix-sdk's MSRV "
                    f"{'.'.join(str(part) for part in msrv)}")

    def test_windows_image_tag_matches_dockerfile_toolchain(self):
        pins = pinned_toolchains()
        self.assertEqual(
            set(pins["windows builder image tag"]),
            set(pins["windows Dockerfile RUST_TOOLCHAIN"]),
            "the windows builder image tag must encode the Dockerfile toolchain")
        self.assertEqual(
            set(pins[".gitlab/packages.yml windows-builder label"]),
            set(pins["windows Dockerfile RUST_TOOLCHAIN"]),
            "the package lane's windows-builder label must encode the Dockerfile toolchain")

    def test_windows_lane_digest_is_not_the_rust195_image(self):
        digests = lane_windows_digests()
        self.assertTrue(digests, "no windows-builder digest found in .gitlab/packages.yml")
        for digest in digests:
            self.assertNotEqual(
                digest,
                "84a86df5eb3087350cd26ca4412797d2e17f9fc8d4d09f4013e810f63d3b36d6",
                "the package lane still pins the v8 (rust1.95) windows-builder image")


if __name__ == "__main__":
    unittest.main()
