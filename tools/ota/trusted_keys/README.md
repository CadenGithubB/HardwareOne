# Trusted update keys (local, never committed)

The project ships no update key. Each owner builds with their own signing key
(`HW1_OTA_SIGNING_KEY`), and their boards accept only updates signed with it.

This folder is for an owner who wants their own boards to trust a second key
of theirs, for example a backup key. Every `*.pubkey` file here is an RSA-3072
public key ("PUBLIC KEY" PEM) that the firmware and the recovery updater built
on this computer will trust, in addition to the public half of the key they are
built with. git ignores these files: they describe your boards, not the
project.

`cmake/HW1OtaTrustedKeys.cmake` turns the list into a table at configure time;
a manifest names its key by `keyId`, the first 16 hex characters of the SHA-256
of the key's DER SubjectPublicKeyInfo.

Adding a key: put its public half here as `<name>.pubkey`, rebuild and install
both the updater and the firmware. See "Trusted keys and the backup key" in
`docs/OTA_DEVICE_SETUP.md`.

Never put a private key here. The build refuses a file that contains one.
