// SPDX-License-Identifier: GPL-2.0-only
// Run the responder on the Mac and the checker in a disposable SMP guest.
'use strict'
const assert = require('node:assert/strict')
const { once } = require('node:events')
const { createServer, createConnection, isIPv4 } = require('node:net')
const { networkInterfaces } = require('node:os')
const { setTimeout: pause } = require('node:timers/promises')

const bytes = 4 * 1024 * 1024
const streams = 8
const rounds = 8

// Give every connection distinct data so a copy from a neighboring socket fails.
function payload(id) {
  const block = Buffer.alloc(65536)
  for (let i = 0; i < block.length; ++i) block[i] = (id + i * 17) & 255
  return block
}

async function reply(socket, request) {
  assert.equal(request.length, 1)
  const id = request[0]
  const block = payload(id)
  const chunk = id % 2 ? block.subarray(0, 16384) : block
  for (let sent = 0; sent < bytes; sent += chunk.length) {
    if (!socket.write(chunk)) await once(socket, 'drain')
    if (id % 2) await pause(1)
  }
  socket.end()
}

function serve(host) {
  const local = Object.values(networkInterfaces()).flat()
  assert(local.some(n => n.address === host && !n.internal))
  const server = createServer(socket => {
    if (socket.remoteAddress !== host) return socket.destroy()
    socket.setTimeout(30000, () => socket.destroy(new Error('responder timeout')))
    socket.on('error', () => socket.destroy())
    socket.once('data', request => reply(socket, request).catch(() => socket.destroy()))
  })
  server.listen(0, host, () => console.log(host, server.address().port))
}

async function receive(host, port, id) {
  const socket = createConnection({host, port})
  socket.setTimeout(30000, () => socket.destroy(new Error('receive timeout')))
  const block = payload(id)
  let offset = 0
  try {
    socket.write(Buffer.from([id]))
    for await (const chunk of socket) {
      for (let i = 0; i < chunk.length;) {
        const start = offset % block.length
        const n = Math.min(block.length - start, chunk.length - i)
        assert(chunk.subarray(i, i + n).equals(block.subarray(start, start + n)),
          `stream ${id} received incorrect data in range ${offset}..${offset + n - 1}`)
        offset += n
        i += n
      }
    }
    assert.equal(offset, bytes, `stream ${id} received ${offset} bytes`)
  } finally {
    socket.destroy()
  }
}

async function check(host, port) {
  assert(Number.isInteger(port) && port > 0 && port <= 65535)
  for (let r = 0; r < rounds; ++r) {
    await Promise.all(Array.from({length: streams}, (_, i) => receive(host, port, r * streams + i)))
  }
  console.log(`PASS ${rounds * streams} TCP streams, ${rounds * streams * bytes} bytes verified`)
}

const [mode, host, port] = process.argv.slice(2)
assert(isIPv4(host))
if (mode === 'serve') serve(host)
else if (mode === 'check') check(host, Number(port)).catch(error => {
  console.error(error.message)
  process.exitCode = 1
})
else throw new Error('Expected serve ADDRESS or check ADDRESS PORT')
