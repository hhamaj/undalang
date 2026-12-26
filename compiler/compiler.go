// Package compiler is Unda's native backend. it lowers analyzed programs to C
// and runs the system C compiler to get an executable
package compiler

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"

	"undalang/semantic"
)

type Options struct {
	// Output is the executable path, leave it empty to skip the C compiler
	Output string
	// EmitC also writes the generated C to this path when set
	EmitC string
	// Embed puts the layouts, styles and images of a unui program into the
	// executable. without it they are read from disk and followed as they change
	Embed bool
	// CC overrides the C compiler, defaults to $CC and then cc
	CC string
}

// DiagnosticsError means the program failed semantic analysis
type DiagnosticsError struct {
	Program *semantic.Program
}

func (e *DiagnosticsError) Error() string {
	return fmt.Sprintf("%d error(s)", len(e.Program.Diagnostics))
}

// Build analyzes path, generates C and compiles it based on opts
func Build(path string, opts Options) error {
	prog := semantic.AnalyzeFile(path, semantic.Options{Native: true})
	if prog.HasErrors() {
		return &DiagnosticsError{Program: prog}
	}
	var files []embedded
	if opts.Embed {
		files = embedFiles(prog)
		if prog.HasErrors() {
			return &DiagnosticsError{Program: prog}
		}
	}
	src, err := generateC(prog, files)
	if err != nil {
		return err
	}
	if opts.EmitC != "" {
		if err := os.WriteFile(opts.EmitC, []byte(src), 0644); err != nil {
			return err
		}
	}
	if opts.Output == "" {
		return nil
	}
	libs := prog.Libraries
	if usesUnui(prog) {
		flags, err := exec.Command("pkg-config", "--cflags", "--libs", "sdl3", "freetype2", "fontconfig", "libpng", "libjpeg").Output()
		if err != nil {
			return errors.New("the unui module needs pkg-config and the development files of SDL3, FreeType, fontconfig, libpng and libjpeg")
		}
		libs = append(strings.Fields(string(flags)), libs...)
	}
	return CompileC(src, opts.Output, opts.CC, libs...)
}

// CompileC writes src to a temp file and compiles it to output. libs are
// extra linker arguments, a shared library given by path also gets an rpath
// so the executable finds it at runtime
func CompileC(src, output, cc string, libs ...string) error {
	if cc == "" {
		cc = os.Getenv("CC")
	}
	if cc == "" {
		cc = "cc"
	}
	dir, err := os.MkdirTemp("", "unda-build-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)
	cfile := filepath.Join(dir, "main.c")
	if err := os.WriteFile(cfile, []byte(src), 0644); err != nil {
		return err
	}
	args := []string{"-std=gnu11", "-O2", "-o", output, cfile, "-lm", "-pthread"}
	for _, lib := range libs {
		args = append(args, lib)
		if strings.HasSuffix(lib, ".so") || strings.Contains(lib, ".so.") {
			args = append(args, "-Wl,-rpath,"+filepath.Dir(lib))
		}
	}
	cmd := exec.Command(cc, args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	cmd.Stdout = &stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("C compiler (%s) failed: %v\n%s", cc, err, strings.TrimSpace(stderr.String()))
	}
	return nil
}

// DefaultOutput picks an executable name from a source path
func DefaultOutput(path string) string {
	return strings.TrimSuffix(filepath.Base(path), ".unda")
}

func sortStrings(s []string) { sort.Strings(s) }
