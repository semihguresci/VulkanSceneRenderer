# JSON input limits for native tools

The native project, IFC workspace, capture recipe, batch and camera index readers share a
[private CPU reader](../src/utility/BoundedJson.h). Each format owns its
schema, versions, file checks, references and error categories.

## Opening large, trusted files

The normal launch uses the budgets below. When you trust the entire input
set, add `--trusted-metadata` for one run. For example, from the directory
containing the Windows executables, use one of these commands.

```powershell
.\VulkanSceneRenderer.exe --trusted-metadata --review-project "D:\Reviews\site.vsrproject"
.\ReviewProjectValidator.exe --trusted-metadata --inspect-local "D:\Reviews\site.vsrproject"
.\ContainerCapture.exe inspect "D:\Batches\survey" --trusted-metadata
```

The flag applies to **all** projects, recovery payloads and camera archives
opened in that process. Close the app and relaunch normally before opening
untrusted input. Trust is never saved in a project. Native SDK hosts can
start a dedicated process with `CONTAINER_TRUSTED_METADATA=1` for the same
behavior. Avoid setting it globally. The environment also reaches child
processes that inherit it.

Trusted mode removes the default JSON byte and parser event ceilings below
for reads, project saves and batch checkpoint writes. It also removes the
separate 32 MiB camera index ceiling. Recording still reserves space for
receipts, respects job quotas and enforces the recorder's segment format.
The same trusted option is needed to reopen or recover an oversized save.
If the latest checkpoint exceeds the default limit, Project Recovery keeps
it in the list and explains how to restart. It leaves the entire session
intact and disables inspection, recovery and discard for that entry.
Duplicate keys, malformed input, changed files, nesting, version checks,
field and record counts, and source identity checks still apply. The
capture recipe still accepts at most 65,536 source entries. A source
entry identifies a model and its inputs, independent of how many mesh
objects or BIM elements that model contains.

The reader checks the bytes with a streaming parser before building the
in-memory JSON tree. Available RAM, address space and platform file and
string sizes still matter. In a Windows Release test a 240 MiB synthetic
manifest used about 1.17 GiB of peak process working set during inspection.
That test read metadata only. Rendering and model import have separate
resource requirements.

## Default budgets

| Document | Bytes per file | Maximum depth | Events per file | Other limits |
| --- | ---: | ---: | ---: | --- |
| [Review project](review-project-format.md) | 32 MiB | 10 | 33,554,432 | 64 UTF-8 bytes per decoded key and 17 keys per object |
| [Collected review receipt](collect-project.md) `handoff.json` | 128 MiB | 12 | 134,217,728 | Version 1, UTF-8 JSON. Media and model bytes are separate. |
| [IFC federation workspace with a takeoff](ifc-import.md#review-several-ifc-disciplines-together) | 32 MiB | 16 | 33,554,432 | Version 13 only. Legacy version and neural metadata limits still apply. |
| Capture recipe, class map or label map | 16 MiB | 1,023 | 16,777,216 | Recipe schema limits |
| glTF JSON or the JSON chunk of a GLB used by a capture recipe | 128 MiB | 1,023 | 134,217,728 | GLB framing still applies |
| [Capture manifest](local-capture-api.md) `batch.json` | 128 MiB | 64 | 8,388,608 | One manifest per batch |
| Capture checkpoint `progress.json` | 64 KiB | 64 | 4,096 | One current checkpoint per batch |
| Camera session manifest, segment receipt or track status | 512 KiB | 24 | 200,000 | 32 MiB total across all index files for the session |

Limits are inclusive. Whitespace, any byte order mark and the final newline
count toward file size. The parser counts one event per scalar, key, opening
delimiter or closing delimiter. The root has depth zero. Keys and values use
the depth inside their container. A project cannot contain more events than
input bytes, so its event ceiling preserves the existing byte limit.

Keys are unique within each object after JSON escape decoding. Objects in
an array may reuse keys. Invalid UTF-8, raw NUL bytes, extra documents and
non-finite numeric overflow fail parsing. Domain readers still check integer
types, ranges, object shape and relationships.

## Capture sizing and compatibility

The recipe allows 65,536 sources and a million samples. A manifest records
sample counts per source. It repeats dependency receipts for every source
that uses them, even when they share a label file. A per-file recipe limit
alone cannot bound the expanded manifest.

For sizing, a two-source v1 manifest with 166 shader receipts used 33,409
bytes and 1,462 events. Using the first source as a template, assigning
six-character source IDs and one sample per source, and repeating short
`dep-00000.bin` style paths produced these two-space-indented UTF-8 files.

| Sources | Dependencies per source | Bytes | Events |
| ---: | ---: | ---: | ---: |
| 65,536 | 0 | 36,207,843 | 2,295,136 |
| 65,536 | 1 | 47,742,179 | 2,819,424 |
| 65,536 | 8 | 125,730,019 | 6,489,440 |
| 1 | 65,536 | 11,173,645 | 525,699 |

Longer paths or larger dependency lists may exceed the default budget.
Use trusted mode for known input or split the capture into smaller batches.
A checkpoint stores one sample position, renderer build and diagnostic.
A 4,096-character diagnostic with
six-byte escapes, a long sample ID and a typical three-field build record
took about 25 KiB and 30 events. The checkpoint limit leaves room for
additional metadata without allowing arbitrary growth.

Native writers check serialized size and tree limits before publication.
Native inspect and resume reject over-budget or malformed files with
`invalid-result`. Opening or reading a file can fail with `io`. Unsupported
versions still produce `incompatible-version`. Existing oversized files
are left unchanged. These limits apply to the native batch API, independently
of the Python recipe tools.

## Extending the reader

1. Define a per-format policy. For multi-file input, check the remaining
   aggregate budget before allocating and pass the observed size when
   opening the file. Charge each accepted file once across the whole operation.
2. Read once from a local binary file or a borrowed stream at its first byte.
   The reader checks the observed length, trailing EOF and stream errors.
   It cannot detect a concurrent same-length replacement. Parsing borrows the
   bytes synchronously and returns an owning JSON value. The caller retains
   stream ownership and handles cancellation between documents. The reader
   starts no worker and performs no retry.
3. If the format needs a receipt, hash those same bytes with
   `FingerprintContent`. Publish the receipt only after parsing, hashing and
   domain validation succeed. Keep the helper and JSON types internal.
4. Translate failures at the format boundary. Include the document path,
   the one-based byte offset when available, or a parser event and field
   when known. A parser event number is independent of the byte offset.
   Project validation uses the root pointer for parse failures.
5. Add exact-limit and one-over cases to the
   [reader tests](../tests/utility/bounded_json_tests.cpp) and exercise the
   owning reader. The CPU profile runs the shared and project tests. Desktop
   CTest adds `camera_session_index_tests` and
   `installed_capture_api_cpu_regression`, both without GPU initialization.
