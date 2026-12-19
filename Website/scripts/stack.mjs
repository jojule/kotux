// SPDX-License-Identifier: MIT
// One isometric coordinate system for the surfaces, edge pins and assembly guides.
const repeat = (n, draw) => Array.from({length: n}, (_, i) => draw(i)).join('')
const ring = draw => repeat(4, i => `<g transform="rotate(${i * 90})">${draw}</g>`)
const layer = (y, scale, contents) => `<g transform="translate(211 ${y}) scale(${scale})">${contents}</g>`
const face = contents => `<g transform="matrix(.84 .42 -.84 .42 0 0)">${contents}</g>`
const tile = (y, scale, top, edge, contents) => layer(y, scale, `
<path d="M-129.5 0v8q0 2 5 5l116 58q8.5 4 17 0l116 -58q5 -3 5 -5v-8Z" fill="${edge}" stroke="#234fc8" stroke-width="1.6"/>
${face(`<rect x="-80" y="-80" width="160" height="160" rx="10" fill="${top}" stroke="#234fc8" stroke-width="1.8"/>
  ${contents}`)}
`)
const plate = (r, depth, top, left, right) => {
  const w = r * 1.68, h = w / 2
  return `<g stroke="#173da7" stroke-width="1.3" stroke-linejoin="round">
    <path fill="${left}" d="M-${w} 0 0 ${h}v${depth}l-${w} -${h}Z"/>
    <path fill="${right}" d="M${w} 0 0 ${h}v${depth}l${w} -${h}Z"/>
    <path fill="${top}" d="M-${w} 0 0 -${h} ${w} 0 0 ${h}Z"/>
  </g>`
}
const mirrored = content => `<g>${content}
  <g transform="scale(-1 1)">${content}</g></g>`
const leads = (y, n, step, length) => mirrored(repeat(n, i => {
  const x = 8 + i * step
  return `<path d="M${x} ${y-x/2}v${length}l4 -2v-${length}Z" fill="#c5d6ff" stroke="#224fc9"/>`
}))
// Keep the callouts readable when the diagram is scaled to phone width.
const label = (x, y, text, lines, style = '') => `<g transform="translate(${x} ${y})" class="${style}">
  <path d="M0 0l27 -13.5H${373-x}" fill="none" stroke="#405ea6"/>
  <circle r="4.2" fill="#234fdb" stroke="#fff" stroke-width="1.5"/>
  ${text ? `<text class="wide" x="${381-x}" y="-10">${text}</text>` : ''}
  <text class="compact" y="${-8-(lines.length-1)*12}">${lines.map((line,i) =>
    `<tspan x="${381-x}" dy="${i ? 24 : 0}">${line}</tspan>`).join('')}</text>
</g>`

// Pixel mask on the processor die. Dots let the blue substrate show through.
const penguin = [
  '......#####......',
  '.....#######.....',
  '....#########....',
  '....##..#..##....',
  '....##..#..##....',
  '....###ooo###....',
  '....##.ooo.##....',
  '...##.......##...',
  '..###.......###..',
  '..##.........##..',
  '.###.........###.',
  '.###.........###.',
  '..##.........##..',
  '...##.......##...',
  '..oooo#####oooo..',
  '.oooooo...oooooo.'
].map((row, y) => [...row].map((pixel, x) => pixel === '.' ? '' :
  `<rect x="${x*6-51}" y="${y*6-48}" width="6.4" height="6.4" fill="${pixel === '#' ? '#ffffff' : '#a9c5ff'}"/>`
).join('')).join('')

export default `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 600 490">
<style>
  text { font: 16px ui-monospace, Menlo, monospace; fill: #2f4675 }
  .kernel text { fill: #1644c9; font-weight: bold }
  .compact { display: none }
  .platform .compact { display: block }
  @media (max-width: 500px) {
    .wide { display: none }
    .compact { display: block; font-size: 21px }
  }
</style>
<defs>
  <pattern id="grid" width="40" height="20" patternUnits="userSpaceOnUse">
    <path d="M0 0 40 20M0 20 40 0" stroke="#7193cf" stroke-width=".65" fill="none"/>
  </pattern>
  <linearGradient id="glass" x2=".85" y2="1">
    <stop stop-color="#bfdbff" stop-opacity=".85"/>
    <stop offset=".44" stop-color="#ebf5ff" stop-opacity=".8"/>
    <stop offset=".46" stop-color="#fff" stop-opacity=".92"/>
    <stop offset=".66" stop-color="#e6f2ff" stop-opacity=".65"/>
    <stop offset="1" stop-color="#a6caff" stop-opacity=".75"/>
  </linearGradient>
  <linearGradient id="platform" x2="1" y2="1">
    <stop stop-color="#d5e5ff"/><stop offset="1" stop-color="#a5c2fa"/>
  </linearGradient>
  <linearGradient id="edge" x2="1" y2="0">
    <stop stop-color="#87b2ff"/><stop offset=".46" stop-color="#e6f3ff"/>
    <stop offset=".54" stop-color="#96bbff"/><stop offset="1" stop-color="#739eee"/>
  </linearGradient>
  <linearGradient id="lid" x2="1" y2="1">
    <stop stop-color="#436de9"/><stop offset="1" stop-color="#103dcc"/>
  </linearGradient>
  <radialGradient id="fade"><stop offset=".3" stop-color="white"/><stop offset="1" stop-color="white" stop-opacity="0"/></radialGradient>
  <mask id="paper"><ellipse cx="211" cy="245" rx="310" ry="270" fill="url(#fade)"/></mask>
</defs>
<rect width="600" height="490" fill="url(#grid)" mask="url(#paper)" opacity=".38"/>
<g fill="none" stroke="#849dda">
  ${[[48,98],[48,440],[381,59],[381,442]].map(([x,y])=>`<path d="M${x-5} ${y}h10m-5 -5v10"/>`).join('')}
</g>
<g transform="translate(211)" stroke="#7090d9" stroke-dasharray="3 4" fill="none">
  ${mirrored('<path d="M120 78V395"/>')}
</g>

<!-- Apple silicon, with etched circuit traces. -->
${layer(395, .77, `
${face('<rect x="-112" y="-112" width="224" height="224" rx="15" transform="translate(25 25)" fill="#3159ba" opacity=".09"/>')}
<path d="M-183 0v13q0 3 7 7l164 82q12 6 24 0l164 -82q7 -4 7 -7v-13Z" fill="url(#edge)" stroke="#3463d6" stroke-width="1.4"/>
${face(`<rect x="-113" y="-113" width="226" height="226" rx="14" fill="url(#glass)" stroke="#3463d6" stroke-width="1.7"/>
  <rect x="-110" y="-110" width="220" height="220" rx="12" fill="none" stroke="white" stroke-width="2"/>
  <g fill="none" stroke="#719ae7" stroke-width="1.2">
    <rect x="-101" y="-101" width="202" height="202" rx="10"/>
    ${ring(repeat(8, i => {
      const x = i*21-74
      return `<path d="M${x} 94v-${11+i%3*5}l${x>0?-11:11} -11v-22"/>
        <circle cx="${x}" cy="94" r="2.2" fill="#f1f8ff"/>`
    }) + '<circle cx="91" cy="91" r="4" fill="white"/>')}
    <rect x="-56" y="-56" width="112" height="112" rx="7" fill="#c3d9ff"/>
    ${repeat(9, i => `<path d="M${i*11-44} -49v98M-49 ${i*11-44}h98" stroke="white" opacity=".7"/>`)}
  </g>`)}
`)}
<path d="M211 389v45" stroke="#4166cb" stroke-dasharray="4 4"/>

<!-- The Apple operating system. -->
${tile(330, .84, 'url(#platform)', 'url(#edge)',
  '<rect x="-75" y="-75" width="150" height="150" rx="8" fill="none" stroke="white" stroke-width="2"/>')}

<!-- The Kotux Linux kernel. -->
${layer(231, .84, `
${leads(76, 17, 8.4, 30)}
${plate(95, 21, '#3560de', '#244fc7', '#0e329b')}
${face(`<rect x="-94" y="-94" width="188" height="188" fill="url(#lid)" stroke="#789cff" stroke-width="2"/>
  <g stroke="#afc7ff" fill="none" stroke-width="1.4">
    ${ring(repeat(15, i=>`<path d="M${i*10-70} 90v-7l${i>7?-4:4} -4v-6"/>`)+
      '<circle cx="82" cy="82" r="3.5"/><path d="M-74 74H74"/>')}
    <rect x="-68" y="-68" width="136" height="136" stroke="#c9d9ff"/>
    <rect x="-64" y="-64" width="128" height="128" fill="#153eb9" stroke="#567ff2"/>
  </g>${penguin}`)}
${mirrored(repeat(17,i=>{
  const x=8+i*8.4
  return `<path d="M${x} ${82-x/2}v12l4 -2v-12Z" fill="#d5e2ff" stroke="#15369b" stroke-width=".7"/>`
}))}
`)}

<!-- Terminal window with a shell prompt. -->
${tile(118, .9, '#f4f8ff', '#92b1fd', `<path d="M-80 -56v-14q0 -10 10 -10H70q10 0 10 10v14Z" fill="#c5d9ff" stroke="#234fc8" stroke-width="1.8"/>
  ${repeat(3, i => `<circle cx="${i*12-66}" cy="-68" r="3.5" fill="#3866da"/>`)}
  <path d="M-38 -13l24 24 -24 24M1 35h38" fill="none" stroke="#234ddc" stroke-width="11" stroke-linecap="square"/>`)}

${label(314,118,'Linux userspace',['Linux userspace'])}
${label(331,231,'Kotux Linux kernel',['Kotux','Linux kernel'],'kernel')}
${label(310,330,null,['iOS · iPadOS','macOS · visionOS'],'platform')}
${label(331,395,'Apple silicon',['Apple silicon'])}
</svg>`
