package compiler

import (
	"bytes"
	"errors"
	"fmt"
	"html"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strings"

	"undalang/diag"
	"undalang/semantic"
)

// embedded is a file that goes into the executable. path is spelled the way
// the unui module asks for it at runtime
type embedded struct {
	path string
	data []byte
}

var (
	htmlComment = regexp.MustCompile(`(?s)<!--.*?-->`)
	imageSrc    = regexp.MustCompile(`<img\b(?:[^>"']|"[^"]*"|'[^']*')*?\ssrc\s*=\s*("[^"]*"|'[^']*')`)
)

// embedFiles reads the layouts and styles the program names with a string
// literal, and the images whose src is plain text in those layouts. absolute
// paths and paths computed at runtime mean files of the machine the program
// runs on. what can't be read becomes a diagnostic
func embedFiles(prog *semantic.Program) []embedded {
	var files []embedded
	seen := map[string]bool{}
	add := func(name string, at diag.Diagnostic) []byte {
		if strings.HasPrefix(name, "/") || seen[name] {
			return nil
		}
		seen[name] = true
		data, err := os.ReadFile(filepath.Join(prog.Main.Dir, name))
		if err != nil {
			var pathErr *fs.PathError
			if errors.As(err, &pathErr) {
				err = pathErr.Err
			}
			at.Message = fmt.Sprintf("cannot embed %s: %v", name, err)
			prog.Diagnostics = append(prog.Diagnostics, at)
			return nil
		}
		files = append(files, embedded{prog.Main.Dir + "/" + name, data})
		return data
	}
	for _, f := range prog.UIFiles {
		data := add(f.Path, f.At)
		if !f.Layout {
			continue
		}
		// comments turn into spaces, so positions stay right
		data = htmlComment.ReplaceAllFunc(data, func(c []byte) []byte {
			return regexp.MustCompile(`[^\n]`).ReplaceAll(c, []byte(" "))
		})
		dir, _ := path.Split(f.Path)
		for _, m := range imageSrc.FindAllSubmatchIndex(data, -1) {
			src := html.UnescapeString(string(data[m[2]+1 : m[3]-1]))
			if src == "" || strings.HasPrefix(src, "/") || strings.Contains(src, "${") {
				continue
			}
			before := data[:m[2]]
			add(dir+src, diag.Diagnostic{File: diag.DisplayPath(filepath.Join(prog.Main.Dir, f.Path)),
				Line: bytes.Count(before, []byte("\n")) + 1, Column: len(before) - bytes.LastIndexByte(before, '\n')})
		}
	}
	return files
}
