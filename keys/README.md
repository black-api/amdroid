# Update keys

The **public** Ed25519 keys that `.ADU` updates are checked against (see `tools/adu.py`).
A device should accept a patch signed by either one: `main.pub` signs releases,
`backup.pub` is only for replacing a lost or stolen main key.

The OS does not read `.ADU` files yet. Private keys never belong in this repository.
