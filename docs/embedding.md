# Embedding Kotux

Use the same release for headers, service source and archives. Compile
against the include directory and include `<kotux/Client.h>`. Link
libKotuxClient.a into a client that uses the [mapping and startup
helpers](../include/kotux/Client.h). The host supplies the virtual CPU (vCPU) described
in the [Kotux Machine ABI](machine-interface.md). It also owns the socket,
application lifecycle, permission prompts and platform UI.

## macOS

On a Mac with Apple silicon, [build the service or sign a verified copy](building.md#macos-service)
of the unsigned Mac executable. Launch `kotux` as a separate process for
each machine. The Mac application owns the client end of the connection.

1. Create a connected Unix stream socket pair with `socketpair(AF_UNIX, SOCK_STREAM, 0, pair)`.
2. When launching the executable, map the service end to file descriptor 3
   in the child. Close unused copies of both ends. The [service entry point](../service/main.c)
   reads the control protocol on descriptor 3.
3. Use the client end to check status and start the machine. The
   [boot example](../examples/boot.c) shows the launch and handoff.
   A client that runs guest programs continues with the
   [virtual CPU protocol](protocol.md).
4. After a clean halt or durable suspension, close the client socket and
   wait for the service to exit. The service exits on peer EOF even when
   a vCPU worker is waiting.

## iOS and iPadOS

Build or obtain the [unsigned extension](building.md#iphone-and-ipad-extensions)
and its manifest for your platform. Use the matching public source revision
for the headers, installer, entitlements, privacy manifest and plist.

1. Add an ExtensionFoundation extension target with no sources or link
   phase. Include [Extension.xcconfig](../apple/ios/Extension.xcconfig).
   Set KOTUX_SOURCE to this repository and KOTUX_ARTIFACT_DIR to the
   directory containing LinuxKernel and Kotux.json. For normal builds leave
   `KOTUX_VERIFY_DIRTY` unset. To check dirty pages in Debug, set
   `KOTUX_VERIFY_DIRTY=YES` and select `.build/device-verify/extension` or
   `.build/ios-verify/extension` from the corresponding `-verify` build.
   The setting must match `verify_dirty` in the manifest. The installer
   rejects verification builds outside Debug. Give the extension a bundle ID
   under the host ID and the same marketing and build versions as the host.
2. Add a Run Script phase that runs
   `python3 -B "$KOTUX_SOURCE/apple/ios/artifact.py"` and writes
   `$(TARGET_BUILD_DIR)/$(EXECUTABLE_PATH)`. Add
   [PrivacyInfo.xcprivacy](../apple/ios/PrivacyInfo.xcprivacy) to the
   extension's resources. Xcode generates the host-specific bundle metadata
   and signs the copy. Verify its UUID against Kotux.json.
3. Define an app extension point with no UI in the host. Set
   KOTUX_EXTENSION_POINT to its fully qualified identifier in the
   [extension Info.plist](../apple/Info.plist). Set KOTUX_APP_GROUP to a
   provisioned group in the [entitlements](../apple/Shared.entitlements)
   of both signed targets. Store disks and checkpoints in the shared
   container. Keep the service source and libraries in the extension.
   Embed the signed extension in the host’s Extensions directory.
4. Discover the extension by its bundle ID, launch an AppExtensionProcess,
   create an XPC connection and declare an Objective-C interface with
   `attach(_:reply:)` taking a FileHandle and an Int32 reply. Transfer the
   service end once. A zero reply means the socket is ready. Retain the
   process and connection for the lifetime of the machine.
5. Close the socket after halt or successful suspension. Wait for extension
   termination before requesting a replacement. Drop worker translations
   and all old mappings on disconnect.

The [Kotux linker](../apple/ios/link.py) owns the kernel section layout,
[Swift entry point](../apple/ios/KotuxService.swift) and checkpoint guard. The embedding app must not
relink or strip the executable. On launch a missing writable section can
cause `ENOEXEC`. Check `__kotux_data`, `__kotux_bss` and `__percpu` with
`otool -l`.

## Native visionOS

Apple Vision Pro support is experimental. The native adapter runs in the
host process. The iPhone and iPad extension model failed installation
in our native visionOS tests.

A physical Apple Vision Pro running visionOS 27.3 (24N311) rejected the
app-defined extension point at install time. Both a plist declaration and
a compiler-generated binding returned `AppexBundleUnknownExtensionPointIdentifier`.
The installer required an Apple extension point. The visionOS 27.2 and 27.3
simulators also rejected the app-defined extension point.

The native visionOS host links the kernel as an embedded dynamic
framework. Add [Lifecycle.c](../apple/visionos/Lifecycle.c) to it
and add `include/kotux` to the header search path. Set
`DEAD_CODE_STRIPPING = NO`, use the force-load, guard and section alignment flags from the Kotux linker and
export only `_machine_serve`. Call `machine_serve(fd)`
on a serial background queue with a fresh socket pair. Use the framework
UUID when matching saved state.

Quiesce and wait for a durable suspend or halt before disconnecting. The
worker joins guest threads and restores kernel globals before the next
connection. Do not run two instances in the same process. A crash or fatal
protocol violation can terminate the host. Evaluate the implications of
linking the framework before distributing an embedding application.
