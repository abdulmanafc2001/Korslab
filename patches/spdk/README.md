# Changes to SPDK

`make spdk` applies these patches to `third_party/spdk` (pinned at v26.01) before it builds.
A patch that is already applied is skipped.

| Patch | Why |
|---|---|
| 0001 | With TLS, a host could connect under another host's name (Phase 3 step 3.7) |
| 0002 | The Linux initiator could not connect over TLS: AES-256 was chosen although the key is a SHA-256 one, and session tickets break the kernel client (3.7) |

When SPDK is upgraded, check whether upstream has fixed the problem, then drop or refresh
the patch.
