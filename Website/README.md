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

The [homepage](index.html) uses the project's README for the platform table,
name and license sections. The [generator](scripts/build.mjs) reads the project
version, Linux release, Kotux Machine ABI and checkpoint format from the
repository. It renders [docs/](../docs/), SECURITY.md and CONTRIBUTING.md as
static HTML, with the order and summaries in [the catalog](src/catalog.mjs).
Links between guides and to the license stay on kotux.org. Relative links
to source files point to [the main branch on GitHub](https://github.com/jojule/kotux/tree/main).
The build checks each file locally without copying it into the website.
The documentation and navigation work without JavaScript.

## Stand Chat

The [shared layout](src/layout.html) loads the deferred Stand widget on every
page. Stand checks the current page URL for an available responder. The
[site headers](public/_headers) allow the widget scripts, API, WebSocket,
avatar images and styles. The widget loads PT Sans through Google Fonts.
The site's own fonts are served locally.

[knowledge-base.md](knowledge-base.md) is the public help reference for
Stand. Keep it in sync with the documented release. The static site build
does not upload the file to Stand or copy it into `dist/`.

## Cloudflare Web Analytics

Cloudflare injects the beacon when serving the site. The content security
policy allows both the plain and versioned paths for `beacon.min.js` on
`static.cloudflareinsights.com`. After deployment, check the browser network
panel for a successful script load and a POST to `https://kotux.org/cdn-cgi/rum`.
The static HTML needs no additional analytics tag.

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
Inter Tight, Instrument Serif and IBM Plex Mono are served locally with
their respective font licenses in `dist/fonts/`. The GitHub mark comes from
GitHub's Octicons. The build includes its MIT license in `dist/octicons-license.txt`.

The homepage uses the [Tuxigami](https://tuxigami.com/) photo and app icon
and Apple's [App Store badge](https://developer.apple.com/app-store/marketing/guidelines/).
The site's MIT license excludes these assets in `public/tuxigami/`.
Their respective owners retain all rights.
