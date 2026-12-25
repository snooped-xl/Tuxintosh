// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: the program that opens the user's graphical session in an Intel root, in the
// place of loginwindow (guest/session). launchd lets only its job com.apple.loginwindow
// turn a domain into a user's login, so the program is made that job's program: in the
// job cache, which launchd loads the system's jobs from, and in the job's file, which
// launchd compares the cache with.
package main

import (
	"fmt"
	"net/url"
	"os"
	"path/filepath"
	"time"

	"github.com/blacktop/go-plist"
)

const (
	// The file has the name loginwindow, because WindowServer takes its LaunchServices
	// session only from the application check-in of a program with this name.
	intelSessionProgram = "/Library/Application Support/Apfelkern/loginwindow"
	intelSessionUser    = "darwin" // the user prepareMacOSData makes
	loginwindowJob      = "/System/Library/LaunchDaemons/com.apple.loginwindow.plist"
)

// sessionJob makes a loginwindow job start the session program.
func sessionJob(job map[string]any) {
	job["Program"] = intelSessionProgram
	job["ProgramArguments"] = []any{intelSessionProgram, "console", intelSessionUser}
}

// installIntelSession copies the session program into the root and gives it loginwindow's job.
func installIntelSession(root, program string) error {
	b, err := os.ReadFile(program)
	if err != nil {
		return err
	}
	dest := filepath.Join(root, intelSessionProgram)
	if err := os.MkdirAll(filepath.Dir(dest), 0o755); err != nil {
		return err
	}
	if err := writeFileAtomic(dest, b); err != nil {
		return err
	}
	if err := os.Chmod(dest, 0o755); err != nil {
		return err
	}

	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	raw, err := os.ReadFile(cachePath)
	if err != nil {
		return err
	}
	var cache map[string]any
	if _, err := plist.Unmarshal(raw, &cache); err != nil {
		return fmt.Errorf("%s: %w", cachePath, err)
	}
	daemons, _ := cache["LaunchDaemons"].(map[string]any)
	job, _ := daemons[loginwindowJob].(map[string]any)
	if job == nil {
		return fmt.Errorf("%s has no job of loginwindow", cachePath)
	}
	sessionJob(job)
	if err := removeIDroidDesktopJob(root, cache); err != nil {
		return err
	}
	if raw, err = plist.Marshal(cache, plist.BinaryFormat); err != nil {
		return err
	}
	if err := writeFileAtomic(cachePath, raw); err != nil {
		return err
	}
	os.Chmod(cachePath, 0o444)

	jobPath := filepath.Join(root, loginwindowJob)
	if raw, err = os.ReadFile(jobPath); err != nil {
		return err
	}
	var file map[string]any
	if _, err := plist.Unmarshal(raw, &file); err != nil {
		return fmt.Errorf("%s: %w", jobPath, err)
	}
	sessionJob(file)
	if raw, err = plist.Marshal(file, plist.XMLFormat); err != nil {
		return err
	}
	if err := writeFileAtomic(jobPath, raw); err != nil {
		return err
	}
	if err := os.Chmod(jobPath, 0o444); err != nil {
		return err
	}
	if err := seedFinderNewWindowTarget(root); err != nil {
		return err
	}
	if err := makeSessionUserAdmin(root); err != nil {
		return err
	}
	if err := seedStillWallpaper(root); err != nil {
		return err
	}
	return disableMissingIntelHardware(root)
}

// The still picture that seedStillWallpaper chooses, as a path in the root.
const intelWallpaperPicture = "/System/Library/Desktop Pictures/Sonoma.heic"

// seedStillWallpaper makes a picture file the wallpaper of the user. The default of macOS 26
// is an aerial video, and its other own wallpapers draw with Metal. The guest plays no
// such video and has no Metal device, so the desktop stays white with them. The store of
// WallpaperAgent gets the same choice that System Settings writes for "Add Photo". A
// choice that the user made stays: only a missing store and the choice "default" change.
func seedStillWallpaper(root string) error {
	if _, err := os.Stat(filepath.Join(root, intelWallpaperPicture)); err != nil {
		return nil // no such picture in this root
	}
	path := filepath.Join(root, "Users", intelSessionUser, "Library/Application Support/com.apple.wallpaper/Store/Index.plist")
	if raw, err := os.ReadFile(path); err == nil {
		store := map[string]any{}
		if _, err := plist.Unmarshal(raw, &store); err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
		if wallpaperProvider(store) != "default" {
			return nil
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	picture := (&url.URL{Scheme: "file", Path: intelWallpaperPicture}).String()
	configuration, err := plist.Marshal(map[string]any{
		"type": "imageFile",
		"url":  map[string]any{"relative": picture},
	}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	options, err := plist.Marshal(map[string]any{"values": map[string]any{}}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	now := time.Now().UTC()
	choice := func() map[string]any {
		return map[string]any{
			"Type": "linked",
			"Linked": map[string]any{
				"LastSet": now,
				"LastUse": now,
				"Content": map[string]any{
					"Choices": []any{map[string]any{
						"Provider":      "com.apple.wallpaper.choice.image",
						"Files":         []any{},
						"Configuration": configuration,
					}},
					"Shuffle":             "$null",
					"EncodedOptionValues": options,
				},
			},
		}
	}
	raw, err := plist.Marshal(map[string]any{
		"AllSpacesAndDisplays": choice(),
		"SystemDefault":        choice(),
		"Spaces":               map[string]any{},
		"Displays":             map[string]any{},
	}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	if err := writeFileAtomic(path, raw); err != nil {
		return err
	}
	return os.Chmod(path, 0o600)
}

// wallpaperProvider gives the provider of the wallpaper for all spaces and displays in a
// store of WallpaperAgent, or "" if the store has another form.
func wallpaperProvider(store map[string]any) string {
	all, _ := store["AllSpacesAndDisplays"].(map[string]any)
	linked, _ := all["Linked"].(map[string]any)
	content, _ := linked["Content"].(map[string]any)
	choices, _ := content["Choices"].([]any)
	if len(choices) == 0 {
		return ""
	}
	first, _ := choices[0].(map[string]any)
	provider, _ := first["Provider"].(string)
	return provider
}

// The desktop job of iDroid and its files, as paths in the root.
const (
	idroidDesktopJob    = "/System/Library/LaunchAgents/dev.idroid.macos.desktop.plist"
	idroidDesktopFolder = "/Library/Application Support/iDroid"
)

// removeIDroidDesktopJob takes the job dev.idroid.macos.desktop out of the job cache and
// deletes its files. prepareMacOSData installs it for iDroid: a ruby program that turns a
// phone panel and draws a backdrop behind the desktop. This root has a window and the
// wallpaper of macOS. The backdrop window has no size here, and the program was a second
// application with a Dock mark beside the Finder.
func removeIDroidDesktopJob(root string, cache map[string]any) error {
	for _, kind := range []string{"LaunchAgents", "LaunchDaemons"} {
		if jobs, ok := cache[kind].(map[string]any); ok {
			delete(jobs, idroidDesktopJob)
		}
	}
	for _, name := range []string{
		idroidDesktopJob,
		"/Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		idroidDesktopFolder + "/desktop-init.rb",
		idroidDesktopFolder + "/wallpaper.jpg",
	} {
		if err := os.Remove(filepath.Join(root, name)); err != nil && !os.IsNotExist(err) {
			return err
		}
	}
	// The folder goes too if nothing else is in it.
	_ = os.Remove(filepath.Join(root, idroidDesktopFolder))
	return nil
}

// seedFinderNewWindowTarget makes a new Finder window show the home folder of the user. The
// default of the Finder is "Recents", a Spotlight search, and Spotlight does not run in
// this root: the window shows "Loading" without end. A target that the user chose stays.
func seedFinderNewWindowTarget(root string) error {
	path := filepath.Join(root, "Users", intelSessionUser, "Library/Preferences/com.apple.finder.plist")
	prefs := map[string]any{}
	if raw, err := os.ReadFile(path); err == nil {
		if _, err := plist.Unmarshal(raw, &prefs); err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	if _, chosen := prefs["NewWindowTarget"]; chosen {
		return nil
	}
	prefs["NewWindowTarget"] = "PfHm" // the home folder
	prefs["NewWindowTargetPath"] = "file:///Users/" + intelSessionUser + "/"
	raw, err := plist.Marshal(prefs, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	if err := writeFileAtomic(path, raw); err != nil {
		return err
	}
	return os.Chmod(path, 0o600)
}

// makeSessionUserAdmin puts the user of the session into the group admin, as the setup of
// macOS does with the first user of a Mac. Without it, a dialog that asks for the name and
// the password of an administrator refuses the user (Xcode shows one for its components).
// The group record of the local directory lists its members twice: by name and by the
// generated ID of the user record.
func makeSessionUserAdmin(root string) error {
	node := filepath.Join(root, "private/var/db/dslocal/nodes/Default")
	userPath, groupPath := filepath.Join(node, "users", intelSessionUser+".plist"), filepath.Join(node, "groups/admin.plist")
	var user, group map[string]any
	for path, into := range map[string]*map[string]any{userPath: &user, groupPath: &group} {
		raw, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		if _, err := plist.Unmarshal(raw, into); err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
	}
	add := func(key, value string) bool {
		list, _ := group[key].([]any)
		for _, v := range list {
			if v == value {
				return false
			}
		}
		group[key] = append(list, value)
		return true
	}
	changed := add("users", intelSessionUser)
	if ids, _ := user["generateduid"].([]any); len(ids) > 0 {
		if id, _ := ids[0].(string); id != "" && add("groupmembers", id) {
			changed = true
		}
	}
	if !changed {
		return nil
	}
	info, err := os.Stat(groupPath)
	if err != nil {
		return err
	}
	raw, err := plist.Marshal(group, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err := writeFileAtomic(groupPath, raw); err != nil {
		return err
	}
	return os.Chmod(groupPath, info.Mode().Perm())
}
