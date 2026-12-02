// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"fmt"
	"os"
	"regexp"
	"strings"
)

// A launch environment file composed outside this package (the nativeps5 runner's profile, preset and title
// environment) that nps5 build puts into the .app's launch.env: NPS5_LAUNCH_ENV_FILE=<file>. One KEY=VALUE per
// line; blank lines and # comments are skipped.

var envKey = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_]*$`)

// absoluteAllowed are the keys that point outside the .app on purpose: the user's dump (read-only, never copied
// into the bundle) and the user data and save folders, which stay the ones nps5 run uses.
var absoluteAllowed = map[string]bool{
	"NPS5_APP0_DIR":          true,
	"PS4_APP_DIR":            true,
	"KYTY_PIPELINE_LIST_EXE": true,
	"NPS5_USERDATA_DIR":      true,
	"NPS5_SAVEDATA_DIR":      true,
	"PS4RECOMP_DATA_DIR":     true,
}

// systemPrefixes are absolute paths of the operating system, the same on every Mac. /var and /private/var are not
// here: per-user temporary folders (/var/folders/...) live there and differ per machine.
var systemPrefixes = []string{"/usr/", "/bin/", "/sbin/", "/System/", "/Library/", "/dev/"}

// absolutePath reports the first element of a colon-separated value that is an absolute path outside the
// operating system's folders ("" when none): such a value would tie the .app to the machine that built it.
func absolutePath(value string) string {
	if strings.Contains(value, "://") { // a URL, not a file
		return ""
	}
	for _, part := range strings.Split(value, ":") {
		if !strings.HasPrefix(part, "/") {
			continue
		}
		system := false
		for _, p := range systemPrefixes {
			if strings.HasPrefix(part, p) {
				system = true
			}
		}
		if !system {
			return part
		}
	}
	return ""
}

// ParseLaunchEnv checks the text of a launch environment file and returns its KEY=VALUE lines. It fails on a line
// without "=", a key that is not a variable name, and a value that is an absolute path outside the operating
// system's folders unless its key is one that points outside the .app on purpose.
func ParseLaunchEnv(text string) ([]string, error) {
	var out []string
	for n, line := range strings.Split(text, "\n") {
		line = strings.TrimRight(line, "\r")
		if strings.TrimSpace(line) == "" || strings.HasPrefix(strings.TrimSpace(line), "#") {
			continue
		}
		key, value, ok := strings.Cut(line, "=")
		if !ok || !envKey.MatchString(key) {
			return nil, fmt.Errorf("launch environment line %d: want KEY=VALUE, got %q", n+1, line)
		}
		if p := absolutePath(value); p != "" && !absoluteAllowed[key] {
			return nil, fmt.Errorf("launch environment line %d: %s holds the absolute path %s: use ${CONTENTS} or ${SUPPORT}, or leave the variable out", n+1, key, p)
		}
		out = append(out, key+"="+value)
	}
	return out, nil
}

// ReadLaunchEnv reads and checks a launch environment file (ParseLaunchEnv).
func ReadLaunchEnv(path string) ([]string, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	lines, err := ParseLaunchEnv(string(b))
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return lines, nil
}

// kytyLibFromEnv is NPS5_BUILD_KYTY_LIB, an opt-in that only the packer sets (NPS5_KYTY_GPU_LIB is exported by
// scripts/nps5-env.sh in every shell and must not switch `nps5 build` to Kyty): "" when unset, an error when it names a file that is not there.
func kytyLibFromEnv() (string, error) {
	p := os.Getenv("NPS5_BUILD_KYTY_LIB")
	if p == "" {
		return "", nil
	}
	if !fileExists(p) {
		return "", fmt.Errorf("NPS5_BUILD_KYTY_LIB=%s: no such file (build it with scripts/build.sh kyty, or unset the variable for an AnyPS5-only .app)", p)
	}
	return p, nil
}
