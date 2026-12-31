# Open Skydive

The macOS ChatGPT client manages its companion under the guest user's home directory. A direct Dock pin can start that private executable without the client handoff. The optional **Open Skydive** shortcut asks the Mac client to handle its own `codex://skydive` link. ChatGPT handles sign-in, permissions and updates. No account data goes into the shortcut.

Build the desktop with the guest helpers. With the Mac stopped, request installation once from Linux for the default Tuxintosh root.

```sh
data="${XDG_DATA_HOME:-$HOME/.local/share}"
root="$data/Tuxintosh/root"
if [ ! -d "$root" ] && [ -d "$data/Apfelkern/root" ]; then root="$data/Apfelkern/root"; fi
touch "$root/Library/Application Support/Apfelkern/install-skydive-shortcut"
```

Start the Mac normally with application integration enabled. The installer uses the local companion's icon and creates `/Applications/Open Skydive.app`. If the original private companion was already pinned, the shortcut takes its place. The installer saves the previous Dock preferences in `dock-before-skydive.plist` beside the request file. It leaves other pins alone and consumes the request.

To undo the shortcut, remove its pin and the Open Skydive app. Re-pin the original app if desired. Restoring a full Dock backup would also revert later Dock edits.
