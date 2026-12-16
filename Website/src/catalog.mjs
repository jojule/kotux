// SPDX-License-Identifier: MIT
// Order determines the documentation index, sidebar and previous/next links.
export const chapters = [
  ['architecture', 'Architecture', 'See how Linux, the kernel service and the virtual CPU fit together.'],
  ['building', 'Building Kotux', 'Build for Apple Silicon, choose a target SDK and test a boot.'],
  ['embedding', 'Embedding', 'Connect the kernel to a host on macOS, iOS, iPadOS or visionOS.'],
  ['machine-interface', 'Kotux Machine ABI', 'Look up virtual CPU operations, shared guest memory initialization and machine control.'],
  ['protocol', 'Virtual CPU protocol', 'Implement virtual CPU execution, exits and guest address translation.'],
  ['virtual-devices', 'Virtual devices', 'Configure consoles, display, input, audio and file access.'],
  ['networking', 'Networking', 'Discover guest listeners and grant temporary access to host ports.'],
  ['checkpoints', 'Checkpoints', 'Suspend a machine, verify its checkpoint and recover from interruption.'],
  ['releases', 'Releases', 'Track kernel versions, source identity and checkpoint compatibility.'],
  ['security', 'Security', 'Understand trust boundaries and report vulnerabilities.', 'SECURITY.md'],
  ['contributing', 'Contributing', 'Report a problem on GitHub or prepare a change.', 'CONTRIBUTING.md']
].map(([id, title, summary, file]) => ({
  id, title, summary, file: file || `docs/${id}.md`, path: `/docs/${id}/`
}))
