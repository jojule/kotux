// SPDX-License-Identifier: MIT
import { copyFileSync, cpSync, mkdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { dirname, join, posix } from 'node:path'
import { fileURLToPath } from 'node:url'
import { Marked } from 'marked'
import octicons from '@primer/octicons'
import { chapters } from '../src/catalog.mjs'
import stack from './stack.mjs'

process.chdir(fileURLToPath(new URL('..', import.meta.url)))
const read = file => readFileSync(file, 'utf8').trim()
const project = file => read(join('..', file))
const escape = s => s.replaceAll('&','&amp;').replaceAll('<','&lt;').replaceAll('>','&gt;').replaceAll('"','&quot;')
const fill = (source, fields) => source.replace(/\{\{(\w+)\}\}/g, (_, key) => {
  if (!(key in fields)) throw Error('Missing ' + key)
  return fields[key]
})
function define(file, name) {
  const match = project(file).match(new RegExp('^#define ' + name + ' (\\d+)', 'm'))
  if (!match) throw Error('Missing ' + name + ' in ' + file)
  return match[1]
}
const machine = 'include/kotux/Machine.h'
// Never point the release links at an unpublished development build.
const development = project('VERSION').endsWith('-dev')
const version = development ? JSON.parse(read('package.json')).version : project('VERSION')
const release = {
  version, linux: project('kernel/release'),
  abi: [define(machine,'KOTUX_ABI_MAJOR'), define(machine,'KOTUX_ABI_MINOR')].join('.'),
  checkpoint: development
    ? project('README.md').match(/^\*\*Stable release .*checkpoint format (\d+)/m)[1]
    : define('service/checkpoint.c','COMPRESSED_FORMAT')
}
const icon = d => `<svg aria-hidden="true" width="18" height="18" viewBox="0 0 20 20" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round" stroke-linecap="round"><path d="${d}"/></svg>`
const arrow = icon('M3 10h14m-6-6 6 6-6 6')
const down = icon('M10 3v14m-6-6 6 6 6-6')
const out = icon('M5 15 15 5M5 5h10v10')
const repository = 'https://github.com/jojule/kotux'
const github = octicons['mark-github'].toSVG({width:24, height:24})
const layout = read('src/layout.html')
const nav = [['/', 'Overview'], ['/docs/', 'Documentation'], ['/docs/releases/', 'Releases'], ['/#about','About']]
const paths = new Map(chapters.map(ch => [ch.file, ch.path]))
paths.set('LICENSE', '/license/')
paths.set('README.md', '/')
const urls = []
const output = (file, content) => {
  mkdirSync(dirname('dist/' + file), {recursive: true})
  writeFileSync('dist/' + file, content + '\n')
}
function page(path, title, description, content) {
  const active = path.startsWith('/docs/') && path !== '/docs/releases/' ? '/docs/' : path
  const navigation = nav.map(([href, text]) =>
    `<a href="${href}"${href === active ? ' aria-current="page"' : ''}>${text}</a>`).join('')
  const html = fill(layout, {path, title:escape(title), description:escape(description), navigation, content, repository, github})
  if (path === '/404.html') return output('404.html', html)
  urls.push('https://kotux.org' + path)
  output(path.slice(1) + 'index.html', html)
}

// Keep guides on the site and link to source on GitHub. Check local files
// while building so a stale reference fails even offline.
function markdown(file, text = project(file)) {
  const parser = new Marked({ renderer: {
    html({text}) { return escape(text) },
    link({tokens, href}) {
      const label = this.parser.parseInline(tokens)
      if (/^https:\/\//.test(href)) return `<a href="${escape(href)}">${label}</a>`
      const [relative, fragment] = href.split('#', 2)
      const target = relative ? posix.join(posix.dirname(file), relative) : file
      const suffix = fragment ? '#' + escape(fragment) : ''
      if (paths.has(target)) return `<a href="${paths.get(target)}${suffix}">${label}</a>`
      if (target.startsWith('.') || posix.isAbsolute(relative)) throw Error('Invalid path: ' + href)
      project(target)
      const source = target.split('/').map(encodeURIComponent).join('/')
      return `<a href="${repository}/blob/main/${source}${suffix}">${label}</a>`
    },
    heading({tokens, text, depth}) {
      const slug = text.toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/-$/, '')
      return `<h${depth} id="${slug}">${this.parser.parseInline(tokens)}</h${depth}>\n`
    }
  } })
  return parser.parse(text).replaceAll('<table>', '<div class="table"><table>').replaceAll('</table>', '</table></div>')
}

rmSync('dist', {recursive:true, force:true})
cpSync('public', 'dist', {recursive:true})
copyFileSync('src/site.css','dist/site.css')
output('stack.svg', stack)
copyFileSync('node_modules/@primer/octicons/LICENSE', 'dist/octicons-license.txt')
mkdirSync('dist/fonts', {recursive:true})
for (const [family, dir, stem] of [
  ['inter-tight', '@fontsource-variable/inter-tight', 'inter-tight-latin-wght-normal'],
  ['instrument-serif', '@fontsource/instrument-serif', 'instrument-serif-latin-400-italic'],
  ['plex-mono', '@fontsource/ibm-plex-mono', 'ibm-plex-mono-latin-400-normal']
]) {
  const root = 'node_modules/' + dir
  copyFileSync(`${root}/files/${stem}.woff2`, `dist/fonts/${family}.woff2`)
  copyFileSync(`${root}/LICENSE`, `dist/fonts/${family}-license.txt`)
}
const sections = project('README.md').split(/^## /m)
function section(title) {
  const part = sections.find(s => s.startsWith(title + '\n'))
  if (!part) throw Error('Missing README section ' + title)
  return markdown('README.md', part.slice(title.length))
}
page('/', 'Kotux — Linux for Apple devices', 'Kotux runs Linux on iOS, iPadOS and macOS on Apple silicon. Support for visionOS is experimental. Explore the open source kernel and Kotux Machine ABI.',
  fill(read('index.html'), {...release, arrow, down, out, repository, platforms:section('Supported platforms'), story:section('Why Kotux?'), license:section('License and origins')}))

const docList = chapters.map(ch => `<a class="chapter" href="${ch.path}"><div><strong>${ch.title}</strong><span>${ch.summary}</span></div>${arrow}</a>`).join('')
page('/docs/', 'Documentation — Kotux', 'Guides and reference for building and embedding Kotux and working with the Kotux Machine ABI.',
  `<section class="reading index"><p class="eyebrow"><span></span>Kotux ${version}</p>
    <h1>Documentation</h1><p class="lead">Start with the architecture or build Kotux on a Mac. The protocol reference covers Kotux Machine ABI ${release.abi}.</p>
    <div class="chapters">${docList}</div></section>`)
for (const [i, ch] of chapters.entries()) {
  const menu = chapters.map(item => `<a href="${item.path}"${item===ch?' aria-current="page"':''}>${item.title}</a>`).join('')
  const next = chapters[i+1]
  const back = chapters[i-1]
  const pager = `<nav class="pager" aria-label="Adjacent guides">
    <a href="${back?.path ?? '/docs/'}">← ${back?.title ?? 'Documentation'}</a>
    ${next ? `<a href="${next.path}">${next.title} →</a>` : ''}</nav>`
  page(ch.path, ch.title + ' — Kotux', ch.summary,
    `<div class="wrap docs"><nav class="side" aria-label="Documentation"><a href="/docs/">All documentation</a>${menu}</nav>
    <article><div class="crumb"><a href="/docs/">Documentation</a> / ${ch.title}</div>${markdown(ch.file)}${pager}</article></div>`)
}
page('/license/', 'Licensing — Kotux', 'Kotux licenses, the Linux syscall exception and interoperability through the Kotux Machine ABI.',
  `<article class="reading"><h1>Licensing</h1><pre>${escape(project('LICENSE'))}</pre>
  <h2>License texts</h2>${['GPL-2.0-only','MIT','Linux-syscall-note'].map(id =>
    `<details><summary>${id}</summary><pre>${escape(project('LICENSES/' + id + '.txt'))}</pre></details>`).join('')}</article>`)
page('/404.html','Page not found — Kotux','This page could not be found.',
  `<article class="reading"><h1>Page not found</h1><p>Try the <a href="/docs/">documentation index</a> or <a href="/">Kotux homepage</a>.</p></article>`)
output('sitemap.xml', `<?xml version="1.0" encoding="UTF-8"?>
<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">
${urls.map(url => '  <url><loc>' + url + '</loc></url>').join('\n')}
</urlset>`)
console.log(`Built ${urls.length} pages plus 404 for Kotux ${version}`)
