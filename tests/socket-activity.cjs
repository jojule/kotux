// SPDX-License-Identifier: GPL-2.0-only
// Exercise ordinary UDP listener turnover while two TCP clients are active.
// Use a disposable two-CPU guest and the same Mac for both ends of the test.
'use strict'
const assert = require('node:assert/strict')
const { fork } = require('node:child_process')
const { createSocket } = require('node:dgram')
const { once } = require('node:events')
const { createConnection, createServer, isIPv4 } = require('node:net')
const { networkInterfaces } = require('node:os')

function serve(address) {
  const local = Object.values(networkInterfaces()).flat()
  assert(local.some(n => n.address === address && n.family === 'IPv4' && !n.internal))
  const server = createServer(socket => {
    socket.on('error', () => socket.destroy())
    if (socket.remoteAddress === address) socket.end('ok\n')
    else socket.destroy()
  })
  server.listen(0, address, () => console.log(address, server.address().port))
}

async function datagrams() {
  for (let i = 0; i < 15000; i++) {
    const udp = createSocket('udp4')
    udp.bind(0, '10.0.0.1')
    await once(udp, 'listening')
    udp.close()
  }
}

async function stream(host, port) {
  for (let i = 0; i < 2500; i++) {
    const socket = createConnection({host, port})
    socket.setTimeout(10000, () => socket.destroy(new Error('local TCP timeout')))
    let response = ''
    socket.on('data', bytes => { response += bytes })
    await once(socket, 'close')
    assert.equal(response, 'ok\n')
  }
}

async function check(host, port) {
  assert(isIPv4(host) && Number.isInteger(port) && port > 0 && port <= 65535)
  const child = fork(__filename, ['udp'])
  try {
    const [status] = await Promise.all([once(child, 'exit'), stream(host, port), stream(host, port)])
    assert.deepEqual(status, [0, null])
    console.log('PASS 15000 UDP listeners and 5000 TCP replies')
  } finally {
    if (child.exitCode === null && child.signalCode === null) child.kill()
  }
}

const [mode, host, port] = process.argv.slice(2)
if (mode === 'serve') serve(host)
else if (mode === 'udp') datagrams().catch(fail)
else if (mode === 'check') check(host, Number(port)).catch(fail)
else throw new Error('Expected serve ADDRESS or check ADDRESS PORT')

function fail(error) {
  console.error(error)
  process.exitCode = 1
}
