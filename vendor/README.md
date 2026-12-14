# Private native dependencies

## Authority boundary

This manifest owns the provenance, licenses and integration adaptations of the
sources in this directory. The [structured-data contract](../docs/spec/structured.md)
owns implemented JSON behavior; the [CAS contract](../docs/spec/cas.md) owns the
native pack codec. Existing Meson-wrap dependencies remain declared
in `subprojects/`.

These files are checked in. Builds perform no downloads for these dependencies,
install no vendor headers and expose no vendor symbols. `src/structured.c`
compiles yyjson/Ryu; `src/cas_pack.c` compiles miniz. Each implementation has
internal linkage in its sole private translation unit.

Retrieval used `curl --fail --silent --show-error -L` against immutable raw-file
URLs, then `sha256sum` over every downloaded file. The URL patterns are
`https://raw.githubusercontent.com/ibireme/yyjson/8b4a38dc994a110abaec8a400615567bd996105f/src/FILE`
(for `yyjson.c` and `yyjson.h`; `LICENSE` is at the revision root) and
`https://raw.githubusercontent.com/ulfjack/ryu/4c0618b0e44f7ef027ebae05d2cc7812048f7c8f/PATH`
(where `PATH` is the path below after removing the leading `ryu/` directory).
Upstream commit identities were resolved with `git ls-remote`; the yyjson tag is
annotated, so the commit above is its peeled target, not the tag-object hash.

## yyjson

- Upstream: <https://github.com/ibireme/yyjson>
- Release: `0.12.0`; peeled commit
  `8b4a38dc994a110abaec8a400615567bd996105f`.
- License: MIT; see `yyjson/LICENSE`.
- Reviewed subset: strict UTF-8/Unicode JSON reader, raw number tokens, custom
  allocator and correctly rounded binary64 number conversion.
- Integration: `yyjson_api` is `static`; writer, utility and incremental-reader
  APIs are disabled. The upstream fast floating-point reader remains enabled;
  no locale-sensitive libc conversion fallback is selected. Documents parse
  numbers as raw tokens so arbitrarily large integers never pass through a
  binary64 conversion. Only tokens containing a decimal point or exponent use
  `yyjson_read_number`. Compile-time checks require IEEE-754 binary64, reject
  disabled fast conversion (rather than selecting `strtod`) and reject compiler
  fast-math mode. No upstream source files are modified.

## Ryu

- Upstream: <https://github.com/ulfjack/ryu>
- Commit: `4c0618b0e44f7ef027ebae05d2cc7812048f7c8f`.
- Licenses: Apache-2.0 OR BSL-1.0; see `ryu/LICENSE-Apache2` and
  `ryu/LICENSE-Boost`.
- Reviewed subset: binary64 shortest round-trip formatting (`d2s`) and its
  full-table/intrinsic dependencies.
- Integration: the public header is suppressed inside the private translation
  unit; forward declarations give all three compiled formatter entry points
  internal linkage. Only `d2s_buffered_n` is used. Native serialization adjusts
  its scientific notation to CPython's fixed/exponent thresholds, mandatory
  `.0` for integral floats, lowercase `e`, explicit exponent sign and minimum
  two exponent digits. Ryu's allocating formatter is not called. Read-side
  conversion belongs to yyjson rather than Ryu's limited-length `s2d` interface.
  No upstream source files are modified.

## miniz

- Upstream: <https://github.com/richgel999/miniz>
- Release: `3.0.2`; commit `293d4db1b7d0ffee9756d035b9ac6f7431ef8492`.
- License: MIT; `miniz/LICENSE` is copied unchanged from that commit.
- Reviewed subset: streaming level-6 deflate and RFC 1950 inflate with Adler-32.
- Integration: `MINIZ_EXPORT` is `static`. Archive, archive-writing, stdio, time,
  zlib-compatible aliases and default allocation are disabled. Explicit bounded
  per-stream allocators are used; convenience heap helpers are never called.
  Builds need neither CMake nor an external miniz/zlib package.

The single-file header was generated once using upstream's
`BUILD_HEADER_ONLY=ON`. Before generation, the only source adaptation removes
`extern ` from exactly these three declarations in `miniz_common.h`:

```diff
-extern MINIZ_EXPORT void *miniz_def_alloc_func(void *opaque, size_t items, size_t size);
-extern MINIZ_EXPORT void miniz_def_free_func(void *opaque, void *address);
-extern MINIZ_EXPORT void *miniz_def_realloc_func(void *opaque, void *address, size_t items, size_t size);
+MINIZ_EXPORT void *miniz_def_alloc_func(void *opaque, size_t items, size_t size);
+MINIZ_EXPORT void miniz_def_free_func(void *opaque, void *address);
+MINIZ_EXPORT void *miniz_def_realloc_func(void *opaque, void *address, size_t items, size_t size);
```

This permits static linkage without the invalid `extern static` storage class.
No other upstream source changes are applied. Reproduce in an empty temporary
directory (CMake 4 requires the policy compatibility argument shown):

```sh
curl --fail --silent --show-error -L \
  https://codeload.github.com/richgel999/miniz/tar.gz/293d4db1b7d0ffee9756d035b9ac6f7431ef8492 \
  -o miniz.tar.gz
mkdir source
tar -xzf miniz.tar.gz -C source --strip-components=1
# Apply the three-declaration patch above to source/miniz_common.h.
cmake -S source -B generated -DBUILD_HEADER_ONLY=ON \
  -DBUILD_EXAMPLES=OFF -DINSTALL_PROJECT=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cp generated/amalgamation/miniz.h vendor/miniz/miniz.h
cp source/LICENSE vendor/miniz/LICENSE
sha256sum vendor/miniz/miniz.h vendor/miniz/LICENSE
```

Generated patched header and unchanged notice:

```text
10fb1d41ebc73a164cddb56fa2f4b3aba82b4eebe56158c4325dc2ad5e10894a  miniz/miniz.h
0115478d567121238cf6cc1c0c361926cf07a49d9e4c9e66da97fac6a01646b3  miniz/LICENSE
```

## SHA-256 of checked-in yyjson/Ryu upstream files

```text
45e384d3d52c73cba3a64d6e6c25d47cd738cd8a55c30629e3201046eda62947  yyjson/LICENSE
ac2e9bbb2e2d9149d90878d40506a1d624fa0b33c979a11b61075c54782c6d6a  yyjson/yyjson.c
175867c5493a5df648cec566717fa1c29aa2f6096f5f0cf1efad0b65e1f6d7b3  yyjson/yyjson.h
0bbd71d26da6193e678d0776cf418f43f287c73d6fd6725353df0aadf70f2a19  ryu/ryu/common.h
d24323c7eb77d63f1e52c415212b50060b776f0883525d907d04954fcd48cf64  ryu/ryu/d2s.c
2618f6e5fae6c4443899b184efe3d08295dd267dc9f1a994c983c7caca59ebe6  ryu/ryu/d2s_full_table.h
1d05702f2edacce428223d4b43dd3095c1bd1f3ad30128ce1761d84356dddc7d  ryu/ryu/d2s_intrinsics.h
8b782573abc0b8554d74163ae6c02f0beb5c30d1e63eaebdb0ddf2c98d817e01  ryu/ryu/digit_table.h
b7feab0ba1df5e9ef3d602f386592ad152491405e49b408fb21c0e0e9e6bfb16  ryu/ryu/ryu.h
c71d239df91726fc519c6eb72d318ec65820627232b2f796219e87dcf35d0ab4  ryu/LICENSE-Apache2
c9bff75738922193e67fa726fa225535870d2aa1059f91452c411736284ad566  ryu/LICENSE-Boost
```
