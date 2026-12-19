// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict'
import { existsSync, readFileSync, readdirSync, statSync } from 'node:fs'
import { chapters } from '../src/catalog.mjs'

const guides = readdirSync('../docs').filter(f => f.endsWith('.md'))
assert.deepEqual(chapters.filter(c => c.file.startsWith('docs/')).map(c => c.file.slice(5)).sort(), guides.sort())
const origin = 'https://kotux.org'
const paths = ['/', '/docs/', '/license/', ...chapters.map(c => c.path), '/404.html']
const filename = path => 'dist' + path + (path.endsWith('/') ? 'index.html' : '')
const read = file => readFileSync(file, 'utf8')
const sitemap = read('dist/sitemap.xml')
const home = read('dist/index.html')
const widget = '<script defer src="https://cdn.stand.chat/widget/stand.js" data-stand-id="a0a46ab8-43bb-4613-8861-aa118c11da39"></script>'
const headers = read('dist/_headers')
// Cloudflare injects the versioned beacon at the edge, after static checks.
const policy = headers.match(/^ +Content-Security-Policy: (.+)$/m)[1].split(';').map(rule => rule.trim())
assert(policy.includes('script-src https://cdn.stand.chat/widget/ ' +
  'https://static.cloudflareinsights.com/beacon.min.js https://static.cloudflareinsights.com/beacon.min.js/'))
assert(policy.includes('connect-src https://api.stand.chat wss://api.stand.chat https://kotux.org/cdn-cgi/rum'))
const repository = 'https://github.com/jojule/kotux'
const sourceRoot = repository + '/blob/main/'
assert(home.includes('<pre><code><span>$</span> git clone ' + repository + '.git\n<span>$</span> cd kotux\n'))
const tag = 'v' + read('../VERSION').trim()
const releases = read(filename('/docs/releases/'))
assert(home.includes('<span>$</span> git switch --detach ' + tag + '\n'))
for (const html of [home, releases]) {
  assert(html.includes(`href="${repository}/releases/tag/${tag}"`))
  assert(html.includes(`href="${repository}/releases/download/${tag}/kotux-${tag.slice(1)}-source.tar.gz"`))
}
const about = home.match(/id="about">([\s\S]*?)<\/section>/)?.[1]
assert(about.includes('href="https://jole.fi/" rel="author">Joonas Lehtinen</a>'))
assert(existsSync('dist/octicons-license.txt'))
const reference = read(filename('/docs/machine-interface/'))
const version = reference.match(/Kotux Machine ABI (\d+\.\d+)/)?.[1]
assert(version && home.includes('Kotux Machine ABI ' + version))
assert(read(filename('/docs/')).includes('Kotux Machine ABI ' + version))
assert(read(filename('/license/')).includes('Interoperability through the Kotux Machine ABI'))
assert(reference.includes('Linux ARM64 system call delivery'))
assert(reference.includes(`href="${sourceRoot}include/kotux/Machine.h"`))
assert(read(filename('/docs/embedding/')).includes(`href="${sourceRoot}apple/ios/KotuxService.swift"`))
assert(reference.includes('href="/docs/protocol/"'))
assert(home.includes('href="/license/"'))
const architecture = home.match(/id="architecture">([\s\S]*?)<\/section>/)?.[1]
assert.match(architecture, /iPhone and iPad[^<]*app extension[^<]*separate process/)
assert.match(architecture, /Apple Vision Pro support is experimental\.[^<]*visionOS[^<]*framework[^<]*host app/)
const security = read(filename('/docs/security/'))
assert(security.includes(`href="${repository}/security/advisories/new"`))
assert(security.includes('href="https://jole.fi/">jole.fi</a>'))
assert(home.includes('<em>siemenkota</em>') && home.includes('<em>kota</em>'))
for (const value of ['../VERSION','../kernel/release']) assert(home.includes(read(value).trim()))
for (const path of paths) {
  const html = read(filename(path))
  assert(html.includes('<a class="github" href="' + repository + '" aria-label="Kotux on GitHub"'), path)
  assert(html.includes('octicon-mark-github'), path)
  assert(html.includes(`<a href="${repository}/issues">GitHub Issues</a>`), path)
  assert.equal(html.match(/<h1\b/g)?.length, 1, path)
  assert(!html.includes('{{'), path)
  assert.equal(html.match(/<script\b/gi)?.length, 1, path)
  assert(html.includes(widget), path)
  assert(html.includes('<meta name="author" content="Joonas Lehtinen">'), path)
  const footer = html.match(/<footer\b[^>]*>([\s\S]*?)<\/footer>/)?.[1]
  assert(footer && !/jole\.fi|Joonas Lehtinen/.test(footer), path)
  assert(html.includes(`rel="canonical" href="${origin}${path}"`), path)
  if (path !== '/404.html') assert(sitemap.includes(`<loc>${origin}${path}</loc>`))
  for (const [, href] of html.matchAll(/(?:src|href)="([^"]+)"/g)) {
    const url = new URL(href, origin + path)
    if (url.origin !== origin) {
      assert.equal(url.protocol, 'https:')
      if (href.startsWith(repository + '/blob/')) {
        assert(href.startsWith(sourceRoot), href)
        const file = decodeURIComponent(href.slice(sourceRoot.length).split('#')[0])
        assert(!file.split('/').includes('..') && statSync('../' + file).isFile(), href)
      }
      continue
    }
    const target = filename(url.pathname)
    assert(existsSync(target), `${path} links to missing ${href}`)
    if (url.hash) assert(read(target).includes(`id="${url.hash.slice(1)}"`), href)
  }
}
for (const [, href] of read('dist/site.css').matchAll(/url\("([^"]+)"\)/g)) {
  assert(existsSync(filename(href)), href)
}
for (const name of readdirSync('dist',{recursive:true})) {
  assert(!/\.(?:md|tar|gz|xz|a|c|h|sh|py|m?js)$/.test(name), name)
}
console.log(`Checked ${paths.length} pages, all guide sources, local links, assets, Stand widget, analytics policy and author credit`)
