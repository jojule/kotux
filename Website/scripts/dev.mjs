// SPDX-License-Identifier: MIT
import { watch } from 'node:fs'
import { execFileSync } from 'node:child_process'
import { preview } from 'vite'

const build = () => execFileSync(process.execPath, ['scripts/build.mjs'], {stdio:'inherit'})
build()
const server = await preview({appType:'mpa', preview:{host:'127.0.0.1'}})
server.printUrls()
let timer
for (const path of ['public','src','scripts','index.html','../docs','../VERSION','../README.md','../LICENSE','../LICENSES','../CONTRIBUTING.md','../SECURITY.md','../kernel/release','../include/kotux/Machine.h','../service/checkpoint.c']) {
  watch(path, () => {
    clearTimeout(timer)
    timer = setTimeout(() => {
      try { build() } catch { process.exitCode = 1 }
    }, 120)
  })
}
