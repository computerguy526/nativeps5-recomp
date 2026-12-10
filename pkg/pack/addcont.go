// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
)

// The add-on (downloadable content) manifest of a title: the add-ons the player owns, found by the nativeps5 `nps5 build`
// beside the game (its scripts/nps5lib/addcont.py reads the packages' plain headers) and handed to this build as the
// file NPS5_ADDCONT_FILE names. The bundle carries it as Contents/Resources/addcont.tsv; the runtime answers the
// title's entitlement queries from it (pkg/runtime/modules/libSceAppContent/nps5_addcont.c, the same rules).
//
//	# nps5addcont/1
//	# label	content_id	package_type	download_status
//	EXAMPLEADDON0001	UP0000-PPSA00000_00-EXAMPLEADDON0001	3	4
//
// Ids only: an entitlement label (1-16 of A-Z a-z 0-9 _ - .), the content id or "-", the package type (0-6) and the
// download status (0-4). No paths, no keys, no game content.
const (
	AddcontEnv    = "NPS5_ADDCONT_FILE"
	AddcontFile   = "addcont.tsv"
	addcontFormat = "nps5addcont/1"
	addcontMax    = 2500
)

// Addon is one row of the manifest.
type Addon struct {
	Label          string
	ContentID      string // "" for "-"
	PackageType    uint32
	DownloadStatus uint32
}

var (
	addcontLabelRe = regexp.MustCompile(`^[A-Za-z0-9_.-]{1,16}$`)
	addcontCIDRe   = regexp.MustCompile(`^[A-Za-z0-9_-]{1,47}$`)
)

// ParseAddcont checks manifest text strictly (a build refuses a bad manifest instead of bundling part of it).
func ParseAddcont(text string) ([]Addon, error) {
	var out []Addon
	seen := map[string]bool{}
	format := false
	for n, line := range strings.Split(text, "\n") {
		line = strings.TrimRight(line, "\r ")
		if line == "" {
			continue
		}
		if !format {
			if line != "# "+addcontFormat {
				return nil, fmt.Errorf("add-on manifest: the first line must be %q, got %q", "# "+addcontFormat, line)
			}
			format = true
			continue
		}
		if strings.HasPrefix(line, "#") {
			continue
		}
		f := strings.Split(line, "\t")
		if len(f) != 4 {
			return nil, fmt.Errorf("add-on manifest line %d: want 4 tab-separated columns, got %d", n+1, len(f))
		}
		if !addcontLabelRe.MatchString(f[0]) {
			return nil, fmt.Errorf("add-on manifest line %d: %q is not an entitlement label (1-16 of A-Z a-z 0-9 _ - .)", n+1, f[0])
		}
		if f[1] != "-" && !addcontCIDRe.MatchString(f[1]) {
			return nil, fmt.Errorf("add-on manifest line %d: %q is not a content id", n+1, f[1])
		}
		pt, err1 := strconv.ParseUint(f[2], 10, 32)
		ds, err2 := strconv.ParseUint(f[3], 10, 32)
		if err1 != nil || err2 != nil || pt > 6 || ds > 4 {
			return nil, fmt.Errorf("add-on manifest line %d: package type %q (0-6) or download status %q (0-4) out of range", n+1, f[2], f[3])
		}
		if seen[f[0]] {
			return nil, fmt.Errorf("add-on manifest line %d: the label %s is listed twice", n+1, f[0])
		}
		seen[f[0]] = true
		cid := f[1]
		if cid == "-" {
			cid = ""
		}
		out = append(out, Addon{Label: f[0], ContentID: cid, PackageType: uint32(pt), DownloadStatus: uint32(ds)})
		if len(out) > addcontMax {
			return nil, fmt.Errorf("add-on manifest: more than %d add-ons", addcontMax)
		}
	}
	if !format {
		return nil, fmt.Errorf("add-on manifest: empty (want the line %q first)", "# "+addcontFormat)
	}
	return out, nil
}

// AddcontText writes the manifest of a set of add-ons (the form the runtime reads).
func AddcontText(addons []Addon) string {
	var b strings.Builder
	b.WriteString("# " + addcontFormat + "\n# label\tcontent_id\tpackage_type\tdownload_status\n")
	for _, a := range addons {
		cid := a.ContentID
		if cid == "" {
			cid = "-"
		}
		fmt.Fprintf(&b, "%s\t%s\t%d\t%d\n", a.Label, cid, a.PackageType, a.DownloadStatus)
	}
	return b.String()
}

// writeAddcont puts the manifest into the bundle's Resources folder (nothing for a title without add-ons; assemble
// starts from an empty bundle, so no manifest of an earlier build stays behind).
func writeAddcont(res, text string) error {
	if text == "" {
		return nil
	}
	return os.WriteFile(filepath.Join(res, AddcontFile), []byte(text), 0o644)
}

// addcontFromEnv reads and checks the manifest NPS5_ADDCONT_FILE names: the text to bundle and its add-ons, or "" and
// none when the variable is unset or empty (a title without add-ons: the bundle gets no manifest).
func addcontFromEnv() (string, []Addon, error) {
	f := os.Getenv(AddcontEnv)
	if f == "" {
		return "", nil, nil
	}
	b, err := os.ReadFile(f)
	if err != nil {
		return "", nil, fmt.Errorf("%s: %w", AddcontEnv, err)
	}
	addons, err := ParseAddcont(string(b))
	if err != nil {
		return "", nil, fmt.Errorf("%s %s: %w", AddcontEnv, f, err)
	}
	if len(addons) == 0 {
		return "", nil, nil
	}
	return AddcontText(addons), addons, nil
}
