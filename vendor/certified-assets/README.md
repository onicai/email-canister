# icpp-certified-assets

Serve certified web assets from a C++ canister on the Internet Computer, built
with [icpp-pro](https://github.com/icppWorld/icpp-pro).

The HTTP gateways of the Internet Computer check each answer of a canister
against a certificate, and refuse it when a node changed it
([response verification](https://docs.internetcomputer.org/references/http-gateway-protocol-spec),
version 2). They do so at `<canister-id>.icp0.io`, not at the `raw` addresses,
such as `<canister-id>.raw.icp0.io`. This library makes the certificates, in C++:

- files that are compiled into the wasm, so that a hash of the wasm covers them
- answers that the canister sets at run time, with any headers and status code
- a fallback for every address that has no answer

## Use it

1. Download the archive of a
   [release](https://github.com/icppWorld/icpp-certified-assets/releases), compare
   its SHA-256 with the one in the release's description, and unpack it in your
   repository as `vendor/icpp-certified-assets`:

   ```bash
   sha256sum icpp-certified-assets-vX.Y.Z.tar.gz
   mkdir -p vendor/icpp-certified-assets
   tar -xzf icpp-certified-assets-vX.Y.Z.tar.gz --strip-components 1 -C vendor/icpp-certified-assets
   ```

   Commit it, and note the SHA-256 with it. `version.txt` in it says which release
   it is. It needs icpp-pro 7.6.0 or later, and nothing else.

2. Add it to your `icpp.toml`:

   ```toml
   cpp_paths = ["src/*.cpp", "vendor/icpp-certified-assets/src/*.cpp"]
   cpp_include_dirs = ["vendor/icpp-certified-assets/src"]
   ```

3. Before each build, turn the folder with your files into a C++ file:

   ```bash
   python vendor/icpp-certified-assets/tools/embed_assets.py files src/files.cpp
   ```

   `--exclude '*.map'` leaves files out by name, and `--exclude '/docs/*'` by
   address; the script warns when one matches nothing. Hidden files, such as
   `.env`, stop the build, except `.well-known`.

   The same folder gives the same C++ file, on every system: an accent is always
   one with its letter (Unicode NFC) in an address. The compressed copies come
   from the zlib that Python uses, so for builds that anyone can reproduce, fix
   the versions of both, for example with a container image.

4. Serve them:

   ```cpp
   #include "certified_assets.h"

   using namespace certified_assets;

   extern const std::span<const EmbeddedFile> embedded_files;
   std::unique_ptr<CertifiedAssets> assets;

   // Call this in canister_init and in canister_post_upgrade
   void start(IC_API &ic_api) {
     assets = std::make_unique<CertifiedAssets>();
     assets->add(embedded_files);
     assets->set("/hello", {200, {{"Content-Type", "text/plain"}}, "Hello\n"});
     assets->certify(ic_api);
   }

   void http_request() {
     IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
     IC_HttpRequest request;
     ic_api.from_wire(request);
     ic_api.to_wire(assets->respond(ic_api, request));
   }
   ```

[src/certified_assets.h](src/certified_assets.h) describes every function, and
[example/](example) is a complete canister. To run it on a local network:

```bash
cd example
python ../tools/embed_assets.py files src/files.cpp
icpp build-wasm
icp network start -d
icp deploy
```

## Update it

Your canister keeps the version that it was built with. To hear of new ones, also
those that fix a vulnerability, choose Watch > Custom > Releases on
[GitHub](https://github.com/icppWorld/icpp-certified-assets). Then:

1. Read the [release notes](docs/release-notes) of every version after yours, up to
   the new one: "Breaking changes" and "Update notes".
2. Delete `vendor/icpp-certified-assets`, and unpack the new archive in its place, as
   in step 1 above.
3. Run `embed_assets.py`, build, test, and upgrade your canister.

## Good to know

- **Call `certify` after every change**, before the message ends. Until then,
  `respond` traps, rather than give an answer that the gateways refuse.
- **An upgrade forgets the answers that were set at run time.** Set them again in
  `canister_post_upgrade`. The embedded files are those of the new wasm.
- **Addresses:** `/docs/index.html` also answers at `/docs/`, but not at `/docs`.
  Paths are decoded, and the query string makes no difference.
- **Embedded files keep their address:** nothing can replace or remove them at run
  time.
- **Every method gets the answer of a GET.** A certificate doesn't cover the
  method, so an answer for only some methods could be passed off as the answer to
  another. The gateways leave out the body for HEAD.
- **Compression:** an embedded file comes with a gzip copy when that is smaller,
  for browsers that accept it.
- **Limits:** 2,000,000 bytes for a body, 65,536 for the headers together. There
  are no range requests, and no answers with status code 206 or below 200.
- **No ETag:** a browser that asks again gets the whole file. Set `Cache-Control`
  to avoid that.
- **Mistakes trap**, with a message that starts with `certified_assets:`.
- The library exports no canister methods.

An answer takes about 0.1 million instructions for a small site, and there is
nothing to pay for a query.

## Develop

`make` has the steps, in the order of [the CI](.github/workflows/cicd.yml):

| Step                | What it does                                                          |
|---------------------|-----------------------------------------------------------------------|
| `make check-static` | Checks the format, the types and the style                            |
| `make test-tools`   | Tests the build step                                                  |
| `make test-native`  | Unit tests of the library, on icpp's Mock IC                          |
| `make build`        | Builds the test canister                                              |
| `make deploy`       | Deploys it to a local network                                         |
| `make test-verify`  | Checks its answers with DFINITY's own verifier                        |
| `make test-smoke`   | Tests it, and the example, through the gateway of the local network   |

To release, follow the [release guide](README-Release-Guide.md).

## License

MIT
