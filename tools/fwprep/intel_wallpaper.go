// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: choose one of the static images already present on an Intel Mac.
// Run only with the desktop stopped so WallpaperAgent does not lose updates.
package main

import (
	"flag"
	"fmt"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/blacktop/go-plist"
)

func stillPictureCmd(args []string) error {
	f := flag.NewFlagSet("wallpaper", flag.ContinueOnError)
	root := f.String("root", "", "stopped Intel system")
	name := f.String("picture", "", "file name in System/Library/Desktop Pictures")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *root == "" || f.NArg() != 0 || filepath.Base(*name) != *name || !strings.EqualFold(filepath.Ext(*name), ".heic") {
		return fmt.Errorf("use wallpaper -root DIR -picture NAME.heic")
	}
	picture := filepath.Join("/System/Library/Desktop Pictures", *name)
	info, err := os.Lstat(filepath.Join(*root, picture))
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() || info.Size() == 0 {
		return fmt.Errorf("not a still picture file")
	}
	path := filepath.Join(*root, "Users", intelSessionUser, "Library/Application Support/com.apple.wallpaper/Store/Index.plist")
	raw, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	var store map[string]any
	if _, err = plist.Unmarshal(raw, &store); err != nil {
		return err
	}
	// Leave individual spaces, display overrides and the system-wide default alone.
	choice, _ := store["AllSpacesAndDisplays"].(map[string]any)
	linked, _ := choice["Linked"].(map[string]any)
	content, _ := linked["Content"].(map[string]any)
	images, _ := content["Choices"].([]any)
	if len(images) != 1 {
		return fmt.Errorf("no single linked picture to replace")
	}
	image, _ := images[0].(map[string]any)
	if image["Provider"] != "com.apple.wallpaper.choice.image" {
		return fmt.Errorf("the active selection is not a still image")
	}
	uri := (&url.URL{Scheme: "file", Path: picture}).String()
	encoded, err := plist.Marshal(map[string]any{"type": "imageFile", "url": map[string]any{"relative": uri}}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	image["Configuration"] = encoded
	linked["LastSet"] = time.Now().UTC()
	linked["LastUse"] = linked["LastSet"]
	data, err := plist.Marshal(store, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err = writeFileAtomic(path, data); err != nil {
		return err
	}
	return os.Chmod(path, 0600)
}
