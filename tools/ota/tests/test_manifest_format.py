"""The durable rules of the update manifest: keyId, extra keys, reserved
bytes, minReaderVersion and the data-schema range."""

from __future__ import annotations

import base64
import hashlib
import json
import pathlib
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib

from tools.ota import check_ota_builds, make_manifest


def fields() -> dict[str, object]:
    return {
        "boardId": "feathers3",
        "layoutId": "hw1-f3-ota-v1",
        "projectName": "hardwareone-idf",
        "version": "1.0.0+f3o1",
        "imageSize": 4096,
        "imageSha256": "22" * 32,
        "minUpdaterVersion": "1.0.0",
        "minDataSchema": 1,
        "maxDataSchema": 3,
        "minReaderVersion": 1,
    }


def recrc(payload: bytearray) -> bytes:
    struct.pack_into("<I", payload, 220, zlib.crc32(payload[:220]) & 0xFFFFFFFF)
    return bytes(payload)


class PayloadLayoutTests(unittest.TestCase):
    def test_new_fields_sit_at_their_offsets_little_endian(self) -> None:
        payload = make_manifest.encode_payload(fields())
        self.assertEqual(struct.unpack_from("<HHH", payload, 204), (1, 3, 1))
        self.assertEqual(payload[210:220], bytes(10))
        decoded = make_manifest.decode_payload(payload)
        self.assertEqual(decoded["minDataSchema"], 1)
        self.assertEqual(decoded["maxDataSchema"], 3)
        self.assertEqual(decoded["minReaderVersion"], 1)

    def test_reserved_bytes_are_ignored_by_the_reader(self) -> None:
        payload = bytearray(make_manifest.encode_payload(fields()))
        payload[210:220] = b"\xa5" * 10
        decoded = make_manifest.decode_payload(recrc(payload))
        self.assertEqual(decoded["version"], "1.0.0+f3o1")

    def test_a_newer_reader_requirement_is_refused_as_such(self) -> None:
        payload = bytearray(make_manifest.encode_payload(fields()))
        struct.pack_into("<H", payload, 208, make_manifest.READER_VERSION + 1)
        with self.assertRaisesRegex(ValueError, "needs a newer reader"):
            make_manifest.decode_payload(recrc(payload))

    def test_a_newer_payload_format_is_refused_as_such(self) -> None:
        payload = bytearray(make_manifest.encode_payload(fields()))
        struct.pack_into("<H", payload, 4, 2)
        with self.assertRaisesRegex(ValueError, "needs a newer reader"):
            make_manifest.decode_payload(recrc(payload))

    def test_data_schema_range_must_be_ordered_and_nonzero(self) -> None:
        bad = fields()
        bad["minDataSchema"] = 4
        with self.assertRaisesRegex(ValueError, "minDataSchema"):
            make_manifest.encode_payload(bad)
        bad = fields()
        bad["minDataSchema"] = 0
        with self.assertRaisesRegex(ValueError, "minDataSchema"):
            make_manifest.encode_payload(bad)
        payload = bytearray(make_manifest.encode_payload(fields()))
        struct.pack_into("<HH", payload, 204, 3, 1)
        with self.assertRaisesRegex(ValueError, "data-schema range"):
            make_manifest.decode_payload(recrc(payload))

    def test_default_range_follows_the_source_state_schema(self) -> None:
        header = (
            make_manifest.REPOSITORY / "components/hardwareone/System_ConfigLoad.h"
        ).read_text(encoding="utf-8")
        self.assertIn(
            f"constexpr uint32_t kStateSchema = {make_manifest.source_state_schema()};",
            header,
        )


@unittest.skipUnless(shutil.which("openssl"), "openssl is required")
class EnvelopeKeyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.temporary = tempfile.TemporaryDirectory()
        cls.root = pathlib.Path(cls.temporary.name)
        cls.keys = []
        cls.public_keys = []
        for name in ("release", "backup"):
            key = cls.root / f"{name}-key.pem"
            generated = subprocess.run(
                ["openssl", "genpkey", "-algorithm", "RSA",
                 "-pkeyopt", "rsa_keygen_bits:3072", "-out", str(key)],
                capture_output=True, text=True, check=False,
            )
            if generated.returncode != 0:
                raise RuntimeError(generated.stderr)
            public_key = cls.root / f"{name}-public.pem"
            make_manifest.extract_public_key(key, public_key)
            cls.keys.append(key)
            cls.public_keys.append(public_key)
        cls.envelope = make_manifest.build_envelope(fields(), cls.keys[1])

    @classmethod
    def tearDownClass(cls) -> None:
        cls.temporary.cleanup()

    def test_key_id_is_the_start_of_the_der_spki_sha256(self) -> None:
        der = subprocess.run(
            ["openssl", "pkey", "-pubin", "-in", str(self.public_keys[1]),
             "-outform", "DER"],
            capture_output=True, check=True,
        ).stdout
        expected = hashlib.sha256(der).hexdigest()[:16]
        self.assertEqual(make_manifest.key_id(self.public_keys[1]), expected)
        self.assertEqual(self.envelope["signature"]["keyId"], expected)

    def test_the_named_key_is_picked_from_several(self) -> None:
        payload, signature, signed_key, _ = make_manifest.parse_envelope(self.envelope)
        chosen = make_manifest.verify_signed_by(
            payload, signature, signed_key, self.public_keys
        )
        self.assertEqual(chosen, self.public_keys[1])

    def test_an_unknown_key_id_is_refused_with_a_reason(self) -> None:
        payload, signature, signed_key, _ = make_manifest.parse_envelope(self.envelope)
        with self.assertRaisesRegex(ValueError, f"signed with key {signed_key}"):
            make_manifest.verify_signed_by(
                payload, signature, signed_key, self.public_keys[:1]
            )

    def test_extra_keys_are_ignored_and_required_keys_checked(self) -> None:
        extended = json.loads(json.dumps(self.envelope))
        extended["releaseNotes"] = "added by a later release"
        extended["signature"]["note"] = "also ignored"
        payload, signature, signed_key, _ = make_manifest.parse_envelope(extended)
        make_manifest.verify_signed_by(payload, signature, signed_key, self.public_keys)
        missing = json.loads(json.dumps(self.envelope))
        del missing["signature"]["keyId"]
        with self.assertRaisesRegex(ValueError, "keyId"):
            make_manifest.parse_envelope(missing)

    def test_a_newer_envelope_is_refused_as_such(self) -> None:
        newer = json.loads(json.dumps(self.envelope))
        newer["formatVersion"] = 2
        with self.assertRaisesRegex(ValueError, "needs a newer reader"):
            make_manifest.parse_envelope(newer)

    def test_the_build_audit_reads_the_trusted_key_list(self) -> None:
        build = self.root / "build"
        build.mkdir(exist_ok=True)
        ids = [make_manifest.key_id(path) for path in self.public_keys]
        (build / "hw1_ota_trusted_keys.txt").write_text("\n".join(ids) + "\n")
        self.assertEqual(check_ota_builds.read_trusted_key_ids(build), ids)
        (build / "hw1_ota_trusted_keys.txt").write_text("not-a-key-id\n")
        with self.assertRaisesRegex(ValueError, "malformed"):
            check_ota_builds.read_trusted_key_ids(build)

    def test_signature_still_covers_the_payload(self) -> None:
        tampered = json.loads(json.dumps(self.envelope))
        payload = bytearray(base64.b64decode(tampered["payload"]))
        struct.pack_into("<H", payload, 206, 9)
        tampered["payload"] = base64.b64encode(recrc(payload)).decode("ascii")
        payload_bytes, signature, signed_key, _ = make_manifest.parse_envelope(tampered)
        with self.assertRaises(SystemExit):
            make_manifest.verify_signed_by(
                payload_bytes, signature, signed_key, self.public_keys
            )


if __name__ == "__main__":
    unittest.main()
