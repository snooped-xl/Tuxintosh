// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"archive/zip"
	"bytes"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
)

func TestReadCryptexZIP(t *testing.T) {
	data := bytes.Repeat([]byte("RIDIFF10-test-data"), 4096)
	for _, tc := range []struct {
		name    string
		method  uint16
		corrupt bool
		fail    bool
	}{
		{"stored", zip.Store, false, false},
		{"deflated", zip.Deflate, false, false},
		{"damaged", zip.Deflate, true, false},
		{"reader-fails", zip.Deflate, false, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			var buf bytes.Buffer
			w := zip.NewWriter(&buf)
			entry, err := w.CreateHeader(&zip.FileHeader{Name: "AssetData/payloadv2/image_patches/cryptex-app", Method: tc.method})
			if err != nil {
				t.Fatal(err)
			}
			if _, err := entry.Write(data); err != nil {
				t.Fatal(err)
			}
			if err := w.Close(); err != nil {
				t.Fatal(err)
			}
			r := bytes.NewReader(buf.Bytes())
			z, err := zip.NewReader(r, r.Size())
			if err != nil {
				t.Fatal(err)
			}
			in := installer{asset: r, zip: z}
			f := in.member("payloadv2/image_patches/cryptex-app")
			if tc.corrupt {
				off, err := f.DataOffset()
				if err != nil {
					t.Fatal(err)
				}
				buf.Bytes()[off+int64(f.CompressedSize64)/2] ^= 0x40
			}
			root := t.TempDir()
			dir := filepath.Join(root, "stage")
			called := false
			aborted := errors.New("requested failure")
			err = in.readCryptex(f, dir, func(patch io.ReaderAt, size int64) error {
				called = true
				if tc.corrupt {
					t.Fatal("passed corrupted input to decoder")
				}
				if size != int64(len(data)) {
					t.Fatal("incorrect size")
				}
				b := make([]byte, 31)
				for _, offset := range []int64{size - 31, 0, 9} {
					if _, err := patch.ReadAt(b, offset); err != nil || !bytes.Equal(b, data[offset:offset+31]) {
						t.Fatalf("offset %d: %v", offset, err)
					}
				}
				if tc.fail {
					return aborted
				}
				return nil
			})
			if tc.corrupt {
				if err == nil || called {
					t.Fatal("invalid input accepted")
				}
			} else if !called || (tc.fail && !errors.Is(err, aborted)) || (!tc.fail && err != nil) {
				t.Fatalf("called=%t, err=%v", called, err)
			}
			if tc.method == zip.Store {
				if _, err := os.Stat(dir); !os.IsNotExist(err) {
					t.Fatal("stored patch created staging directory")
				}
			} else if entries, err := os.ReadDir(dir); err != nil || len(entries) != 0 {
				t.Fatalf("stale temporary patch: %v %v", entries, err)
			}
		})
	}
}
