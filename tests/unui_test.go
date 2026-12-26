package tests

import (
	"bytes"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"undalang/compiler"
	"undalang/runner"
)

// buildUI compiles a unui program, or skips where the libraries are missing
func buildUI(t *testing.T, src string) string {
	t.Helper()
	cc := requireCC(t)
	if err := exec.Command("pkg-config", "--exists", "sdl3", "freetype2", "fontconfig").Run(); err != nil {
		t.Skip("SDL3, FreeType or fontconfig is not installed")
	}
	dir := t.TempDir()
	path := filepath.Join(dir, "app.unda")
	if err := os.WriteFile(path, []byte(src), 0644); err != nil {
		t.Fatal(err)
	}
	exe := filepath.Join(dir, "app")
	if err := compiler.Build(path, compiler.Options{Output: exe, CC: cc}); err != nil {
		t.Fatal(err)
	}
	return exe
}

// runUI drives a unui program without a display, see UNDA_UI_SCRIPT in
// unda_unui.c
func runUI(exe, script string, args ...string) (string, string) {
	cmd := exec.Command(exe, args...)
	cmd.Env = append(os.Environ(), "SDL_VIDEODRIVER=dummy", "SDL_RENDER_DRIVER=software",
		"UNDA_UI_SCRIPT="+script+";", "UNDA_GC_THRESHOLD="+gcStressThreshold)
	var out, errOut bytes.Buffer
	cmd.Stdout, cmd.Stderr = &out, &errOut
	cmd.Run()
	return out.String(), errOut.String()
}

const uiViewer = `import "unui" as unui
import "process" as process
let args = process.args()
let win = unui.window("test", 500, 400)
unui.load_style(win, args[1])
unui.load_layout(win, args[0])
let last = unui.run(win, {"n": 1, "items": ["a", "b"]}, {"bad": fn(s) { nil }})
println(last)
`

// the .boxes files are what Chromium makes of the same HTML and CSS, see
// unui/chromium.js
func TestUILayoutMatchesChromium(t *testing.T) {
	exe := buildUI(t, uiViewer)
	files, _ := filepath.Glob("unui/*.boxes")
	if len(files) == 0 {
		t.Fatal("no cases")
	}
	for _, file := range files {
		base, _ := filepath.Abs(strings.TrimSuffix(file, ".boxes"))
		t.Run(filepath.Base(base), func(t *testing.T) {
			data, err := os.ReadFile(file)
			if err != nil {
				t.Fatal(err)
			}
			out, errOut := runUI(exe, "dump", base+".html", base+".css")
			want := strings.Split(strings.TrimSpace(string(data)), "\n")[1:]
			got := strings.Split(strings.TrimSpace(out), "\n")
			if len(got) != len(want)+1 {
				t.Fatalf("%d boxes, want %d\n%s%s", len(got)-1, len(want), out, errOut)
			}
			for i, line := range want {
				var wantTag, gotTag string
				var w, g [4]float64
				fmt.Sscan(line, &wantTag, &w[0], &w[1], &w[2], &w[3])
				fmt.Sscan(got[i], &gotTag, &g[0], &g[1], &g[2], &g[3])
				same := wantTag == gotTag
				for k := range w {
					same = same && math.Abs(w[k]-g[k]) < 0.05
				}
				if !same {
					t.Errorf("Chromium: %s\nUnda:     %s", strings.TrimSpace(line), strings.TrimSpace(got[i]))
				}
			}
		})
	}
}

func TestUIErrors(t *testing.T) {
	exe := buildUI(t, uiViewer)
	for _, c := range []struct{ html, css, script, want string }{
		{"<p>x</p>", "p { colr: red }", "", `a.css:1:5: colr is not supported, did you mean "color"?`},
		{"<p>x</p>", "p {\n  padding: 1px 20 }", "", `a.css:2:3: padding doesn't support "20"`},
		{"<p>x</p>", "p { color: var(--no) }", "", "a.css:1:5: --no is not defined"},
		{"<p>x</p>", "p { --a: var(--a); color: var(--a) }", "", "a.css:1:20: var() refers to itself"},
		{"<p>x</p>", "@media print {}", "", "a.css:1:1: @ rules are not supported"},
		{"<p>x</p>", "p::before {}", "", "a.css:1:2: selector :: is not supported"},
		{"<p>x</p>", "p { color: red", "", "a.css:1:3: { is never closed"},
		{"<p>x", "", "", "a.html:1:1: <p> is never closed"},
		{"<dvi>x</dvi>", "", "", "a.html:1:1: <dvi> is not supported, did you mean <div>?"},
		{`<p onclik="x">x</p>`, "", "", `a.html:1:4: attribute onclik is not supported, did you mean "onclick"?`},
		{"<p>${m}</p>", "", "", "a.html:1:6: identifier not found: m"},
		{"<p>${n + 'x'}</p>", "", "", "a.html:1:8: type mismatch: INTEGER + STRING"},
		{"<p>${items[5]}</p>", "", "", "a.html:1:11: index 5 out of range for an array of length 2"},
		{"<p u-else>x</p>", "", "", "a.html:1:1: u-else needs a u-if element right before it"},
		{`<p onclick="bad">x</p>`, "", "click p", "a.html:1:13: a handler must return the next state, a MAP, got NIL"},
	} {
		dir := t.TempDir()
		html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
		if err := os.WriteFile(html, []byte(c.html), 0644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(css, []byte(c.css), 0644); err != nil {
			t.Fatal(err)
		}
		if _, errOut := runUI(exe, c.script, html, css); errOut != "runtime error: "+c.want+"\n" {
			t.Errorf("%s | %s\ngot  %swant runtime error: %s", c.html, c.css, errOut, c.want)
		}
	}
}

func TestUITodo(t *testing.T) {
	src, err := os.ReadFile("../examples/unui/todo.unda")
	if err != nil {
		t.Fatal(err)
	}
	dir, _ := filepath.Abs("../examples/unui")
	code := strings.NewReplacer(`"todo.html"`, `"`+dir+`/todo.html"`, `"todo.css"`, `"`+dir+`/todo.css"`, "unui.run(", "println(unui.run(", `"left": left})`, `"left": left}))`).Replace(string(src))
	exe := buildUI(t, code)
	out, errOut := runUI(exe, "click #draft; type Buy çay; key Return; click li:last-child .title; click li:first-child .remove; wait 150; click #draft; type hülf; key Left; key Left; key Backspace; type a")
	want := `State(todos: [Todo(id: 2, title: Pick a name, done: true), Todo(id: 3, title: Buy çay, done: true)], draft: half, next_id: 4)` + "\n"
	if out != want || errOut != "" {
		t.Fatalf("got  %swant %s%s", out, want, errOut)
	}
}

// saving a file updates the running program and keeps its state, a broken
// file keeps the old screen
func TestUIReload(t *testing.T) {
	exe := buildUI(t, uiViewer)
	dir := t.TempDir()
	html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
	write := func(path, text string) {
		if err := os.WriteFile(path, []byte(text), 0644); err != nil {
			t.Error(err)
		}
	}
	write(html, "<div></div>")
	write(css, "body { margin: 0 } div { height: 10px }")
	cmd := exec.Command(exe, html, css)
	cmd.Env = append(os.Environ(), "SDL_VIDEODRIVER=dummy", "SDL_RENDER_DRIVER=software", "UNDA_UI_SCRIPT=wait 1500; dump")
	stderr, err := cmd.StderrPipe()
	if err != nil {
		t.Fatal(err)
	}
	var out bytes.Buffer
	cmd.Stdout = &out
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	// the program has to be up before its files change
	exec.Command("sleep", "0.5").Run()
	write(css, "body { margin: 0 } div { height: 1 }")
	line := make([]byte, 200)
	n, _ := stderr.Read(line)
	if got := string(line[:n]); got != "a.css:1:26: height doesn't support \"1\"\n" {
		t.Errorf("got %q", got)
	}
	write(html, "<div></div><section></section>")
	write(css, "body { margin: 0 } div { height: 33px }")
	cmd.Wait()
	for _, want := range []string{"div 0.00 0.00 500.00 33.00", "section 0.00 33.00 500.00 0.00"} {
		if !strings.Contains(out.String(), want) {
			t.Errorf("no %q in\n%s", want, out.String())
		}
	}
}

func TestUINeedsNative(t *testing.T) {
	var out, errOut bytes.Buffer
	code := runner.RunSource("import \"unui\" as unui\nunui.window(\"x\", 1, 1)", &out, &errOut)
	if want := "unui.window needs the native backend"; code != 1 || !strings.Contains(errOut.String(), want) {
		t.Fatalf("exit %d, got %q", code, errOut.String())
	}
}
