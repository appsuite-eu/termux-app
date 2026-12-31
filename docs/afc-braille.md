# Braille console mode (AFC)

This fork of [Termux](https://github.com/termux/termux-app) shares its screen with a screen reader over
the Accessibility Fast Channel (AFC). A braille display then works in Termux as it does on a Linux
console with BRLTTY: fixed rows and columns, free review of the screen and its history, cursor tracking,
cursor routing, and typing in computer braille. It needs a screen reader that knows this channel, such
as Talk Forward.

## What it changes

- `afc/`: the channel itself (shared memory, event descriptors, AIDL handshake).
- `terminal-emulator`: `TerminalScreenGrid` exports the grid, `TerminalCursorRouter` brings the cursor to
  a cell.
- `terminal-view`: tells when the screen changed, and marks its accessibility node.
- `app/.../afc/`: `AfcTerminal` publishes the screen and runs commands; `AfcTerminalService` is what a
  reader binds to.

## Privacy

The channel opens only for an accessibility service that the user has enabled in Android's settings.
Nothing is exported while no reader is connected, or while the terminal is not the window in front.
A connected reader sees everything the terminal shows and can type in it.

## Limits

- Cursor routing sends arrow keys. At a shell prompt it stays on the command being typed: it never
  presses up or down there, which would recall other commands.
- One reader at a time.

## Building

JDK 17, Android SDK and an NDK:

    ./gradlew :terminal-emulator:testDebugUnitTest :app:assembleDebug

Termux's test key is not part of this fork: debug builds are signed with the debug key of the machine
that builds them. They cannot be installed over another Termux, and plugins must have the same signature.

Releases (`:app:assembleRelease`) are signed with the key named by `TERMUX_AFC_KEYSTORE` (alias
`termux-afc`) and `TERMUX_AFC_KEYSTORE_PASSWORD`, or left unsigned without them.

## Licence

As Termux: GPLv3 only, with the exceptions listed in `LICENSE.md`.
