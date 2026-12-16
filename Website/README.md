# kotux.org

Static site for [Kotux](../README.md), by [Joonas Lehtinen](https://jole.fi/).
The package name is `org.kotux`. The domain is `kotux.org`.

## Local preview

Run these commands from `Website/` with Node.js 24 and npm.

```sh
npm ci
npm run dev
```

Open the loopback address printed by Vite. Refresh the browser after saving
a change. For a one-time build, use `npm run build` and `npm run preview`.
Run `npm test` to rebuild and verify the pages, links, guide coverage,
platform support note, release metadata and attribution.

The [homepage](index.html) uses the project's README for the name and
license sections. The [generator](scripts/build.mjs) reads the project
version, Linux release, Kotux Machine ABI and checkpoint format from the
repository. It renders [docs/](../docs/), SECURITY.md and CONTRIBUTING.md as
static HTML, with the order and summaries in [the catalog](src/catalog.mjs).
Links between guides and to the license stay on kotux.org. Relative links
to source files point to [the main branch on GitHub](https://github.com/jojule/kotux/tree/main).
The build checks each file locally without copying it into the website.
The website needs no running service, remote fonts or client JavaScript.

## Cloudflare Workers Static Assets

The [configuration](wrangler.jsonc) serves only `Website/dist/` at the apex
domain. The Worker is named `kotux-site`. Both workers.dev and version
preview URLs are disabled. Deployment is manual.

From the repository root, validate the build and configuration locally.

```sh
./Website/deploy.sh --dry-run
```

For a future public launch, confirm Cloudflare has the active zone, check
for conflicting apex DNS records and sign in with Wrangler. An explicit
`./Website/deploy.sh --publish` uploads the site and attaches the custom
domain. Running the script without a mode exits without publishing.

Original site code and artwork use the [MIT license](../LICENSES/MIT.txt).
Inter Tight and IBM Plex Mono are served locally with their respective
font licenses in `dist/fonts/`. The GitHub mark comes from GitHub's Octicons.
The build includes its MIT license in `dist/octicons-license.txt`.
