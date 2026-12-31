// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"syscall"
	"testing"
)

func TestImageApplicationsLinkNames(t *testing.T) {
	for _, c := range []struct {
		name, link string
		nested, ok bool
	}{
		{" ", "/Applications", false, true},
		{"Drop here", "/Applications/", false, true},
		{" ", "/Applications", true, false},
		{" ", "/Applications/../etc", false, false},
		{" ", "/etc", false, false},
		{" ", "../Applications", false, false},
	} {
		tree := &imageTree{}
		root := &imageNode{tree: tree, kind: syscall.S_IFDIR, children: map[string]*imageNode{}}
		dir, err := root.add("Example.app", syscall.S_IFDIR, 0755)
		if err != nil {
			t.Fatal(err)
		}
		if !c.nested {
			dir = root
		}
		link, err := dir.add(c.name, syscall.S_IFLNK, 0777)
		if err != nil {
			t.Fatal(err)
		}
		link.link = c.link
		root.dropApplicationsLinks()
		if err := root.validateLinks(); (err == nil) != c.ok {
			t.Errorf("%q -> %q (nested %v): %v", c.name, c.link, c.nested, err)
		}
		if root.children["Example.app"] == nil {
			t.Error("removed the application")
		}
	}
}
