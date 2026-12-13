# Updating selected runtime dependencies

The [catalog](../cmake/selected-dependency-catalog.json) defines the eleven
libraries in the desktop runtime inventory. Run this offline check from the
repository root with CMake 3.23 or newer, even before installing vcpkg.

```sh
cmake -P cmake/CheckSelectedDependencies.cmake
```

The check validates the catalog and compares it with declarations in the
[overlay ports](../cmake/vcpkg-overlay-ports). A mismatch reports the catalog
and overlay paths with the expected and actual values. The check reads files
without executing port hooks or downloading archives. Project configuration
runs it before the vcpkg toolchain starts, and Windows packaging repeats it.
Each build profile still discovers only its own dependencies.

## Change one selection

1. Review the upstream release, license and interface. In the corresponding
   catalog row, update the version, source repository and full commit. Hash
   the exact ZIP or tar.gz that the port downloads with SHA-512. Keep the
   archive format consistent with the port's download helper. For stb use
   `snapshot-<commit>` and the separate vcpkg date in `portVersion`.
2. Verify the CMake package and target names. Check `interfaceStatus` and
   `headerApiFamily` against the headers the renderer consumes. TinyGLTF and
   TinyEXR expose legacy C++ interfaces whose API families differ from the
   upstream release numbers.
3. Review the headers and notice produced by the port. Record the SHA-256
   pins using the policies below, and update the versioned notice filename.
   Keep the [release summary](library-versions.md) in sync.
4. Update the port's `vcpkg.json` version field and `portfile.cmake` source
   declaration. For fmt these are the two checked-in overlay files to edit.
   Also check affected exports and payloads, including ImGui's exact GLFW
   requirement, the TinyGLTF and TinyEXR config files and notices, and the
   TinyGLTF JSON adapter. Run the offline check again.
5. [Reconfigure and rebuild](build-and-test.md) against the updated prefix.
   vcpkg verifies the archive during installation. CMake verifies the selected
   package, pinned headers and authentic notices in that prefix. Run the
   affected integration tests. From a clean commit, rebuild the Release
   targets and [stage a Windows ZIP](build-and-test.md#windows-release-package).
   Compare the new inventory and notices with the previous package. Unrelated
   selections and notice bytes should stay unchanged.

To roll back, revert the catalog, overlays, supplements and documentation
together. Repeat the check and rebuild against the previous dependency
prefixes. The original catalog digest and notice hashes should return.
These tests exercise an isolated update and rollback, stale declarations and
invalid inventory data without touching installed packages.

```sh
python -B tests/cmake/selected_overlay_tests.py
python -B tests/cmake/selected_catalog_tests.py
```

## What the hashes cover

- `headerPolicy` and `noticePolicy` specify how to verify upstream files.
  `raw` hashes every byte. `lf` replaces CRLF with LF before hashing and
  preserves other whitespace. EnTT and nlohmann/json use `lf`. The catalog
  itself uses LF in Git and its digest covers the exact file bytes.
- ImGui's `noticeSha256` authenticates the upstream notice. Review its
  embedded-font attributions under [cmake/notices](../cmake/notices).
  `supplementSha256` covers the LF-normalized supplement and `stagedSha256`
  covers the combined notice, including the separating newline. MaterialX's
  `pugiNoticeSourceSha256` pins the source of the bundled pugixml notice.
- The desktop build writes `third_party_licenses/selected-dependencies.json`.
  The `container.selected-dependencies` v1 inventory adds `catalogSha256`.
  Every row retains all catalog fields except the `headers` array, including
  package, target, runtime role, interface, source, archive and notice metadata.
  Releases also carry `releaseVersion`. The row's `sha256` always covers the
  exact staged notice bytes, even when the upstream check uses `lf`.
- On Windows the renderer's link receipt records the same `catalogSha256`.
  Packaging checks the receipt, inventory and checkout, then copies the
  inventory and notices to `THIRD_PARTY_LICENSES` and verifies the staged
  bytes. `build-info.json` records `selected_dependency_catalog_sha256` and
  the inventory rows in `selected_dependencies`.

## Scope

GLM and Vulkan Memory Allocator keep their separate core checks. GoogleTest
is a development dependency and stays out of the runtime inventory.
TinyXML2, Earcut, Manifold, Clipper2, MikkTSpace, Zstandard, the Vulkan SDK,
loader and Slang have separate build or packaging rules. Optional integrations
such as TinyUSDZ, OpenVDB, NanoVDB, Jolt, FFmpeg, meshoptimizer, Draco, OIDN,
OptiX, FSR and DLSS, other codecs and transitive vcpkg dependencies also
remain outside this catalog. See the [manifest](../vcpkg.json) for the
dependencies selected by each feature.
