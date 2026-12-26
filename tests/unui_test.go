package tests

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"image"
	"image/color"
	"image/draw"
	"image/png"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"

	"undalang/compiler"
	"undalang/runner"
)

// buildUI compiles a unui program, or skips where the libraries are missing
func buildUI(t *testing.T, src string) string {
	t.Helper()
	cc := requireCC(t)
	if err := exec.Command("pkg-config", "--exists", "sdl3", "freetype2", "fontconfig", "libpng", "libjpeg").Run(); err != nil {
		t.Skip("SDL3, FreeType, fontconfig, libpng or libjpeg is not installed")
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
		{"<p>x</p>", "p { position: sticky }", "", `a.css:1:5: position doesn't support "sticky"`},
		{"<p>x</p>", "p { z-index: 1.5 }", "", `a.css:1:5: z-index doesn't support "1.5"`},
		{"<p>x</p>", "@media print {}", "", "a.css:1:1: @ rules are not supported"},
		{"<p>x</p>", "p::before {}", "", "a.css:1:2: selector :: is not supported"},
		{"<p>x</p>", "p { color: red", "", "a.css:1:3: { is never closed"},
		{"<p>x", "", "", "a.html:1:1: <p> is never closed"},
		{"<dvi>x</dvi>", "", "", "a.html:1:1: <dvi> is not supported, did you mean <div>?"},
		{`<p onclik="x">x</p>`, "", "", `a.html:1:4: attribute onclik is not supported, did you mean "onclick"?`},
		{`<p onkeydown="bad">x</p>`, "", "", "a.html:1:4: onkeydown needs a key, like onkeydown.escape"},
		{`<p onkeydown.ctrl.escpe="bad">x</p>`, "", "", `a.html:1:19: onkeydown doesn't know the key "escpe", did you mean "escape"?`},
		{"<p u-virtual>x</p>", "", "", "a.html:1:1: u-virtual needs u-for"},
		{`<p><span u-for="i in items" u-virtual>x</span></p>`, "", "", "a.html:1:4: u-virtual needs rows below each other: blocks, a flex column or a flex row that wraps"},
		{"<img alt='x'>", "", "", "a.html:1:1: <img> needs src"},
		{`<p src="a.png">x</p>`, "", "", "a.html:1:4: src only works on img"},
		{"<img src=\"${''}\" width=\"10%\">", "", "", `a.html:1:25: width is a number of pixels, not "10%"`},
		{`<p onkeydown.S="bad">x</p>`, "", "", `a.html:1:14: onkeydown doesn't know the key "S"`},
		{`<p onkeydown.a.b="bad">x</p>`, "", "", `a.html:1:16: onkeydown takes one key, write a second attribute for "b"`},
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

// the other examples start and get through a few steps without an error
func TestUIExamples(t *testing.T) {
	dir, _ := filepath.Abs("../examples/unui")
	for name, script := range map[string]string{
		"menu":       "click #file; click #new; key Up; click li:last-child .more; key Escape; key Delete; key Return; key ?; key Escape",
		"photos":     "jobs; click .grid img; key Right; key Space; key Left; key Escape; click #large; shot /dev/null",
		"background": "click input; key Backspace; key Backspace; key Backspace; click #count; click #fail; click #click; jobs",
		"select":     "press 40 263 3; mouse middle 300 363; click button; key ctrl+A",
	} {
		t.Run(name, func(t *testing.T) {
			src, err := os.ReadFile(filepath.Join(dir, name+".unda"))
			if err != nil {
				t.Fatal(err)
			}
			code := strings.NewReplacer(`"`+name+`.html"`, `"`+dir+`/`+name+`.html"`, `"`+name+`.css"`, `"`+dir+`/`+name+`.css"`, "unui.run(", "println(unui.run(", "\n})", "\n}))").Replace(string(src))
			photos, _ := filepath.Abs("unui")
			out, errOut := runUI(buildUI(t, code), script, photos)
			want := map[string]string{
				"menu":       `last: deleted chapter 12.txt)`,
				"photos":     `message: 2 photos, open: -1, size: large)`,
				"background": `clicks: 1, running: 0, log: [`,
				"select":     `State(from: DOUBLE CLICK A WORD, DON'T STOP AT 3.14, to: Double click a word, don't stop at 3.14, rows: [1, 2, `,
			}[name]
			if errOut != "" || !strings.Contains(out, want) {
				t.Errorf("got %s%swant %s", out, errOut, want)
			}
		})
	}
}

// the launcher reads .desktop files, finds by several words, counts what was
// started and starts it so that it outlives the window
func TestUILauncher(t *testing.T) {
	dir := t.TempDir()
	started := filepath.Join(dir, "started")
	for name, text := range map[string]string{
		"system/applications/a.desktop":      "[Desktop Entry]\nType=Application\nName=Hidden by the user's\nExec=false\n",
		"system/applications/b.desktop":      "[Desktop Entry]\nType=Application\nName=Browser\nName[tr]=Tarayıcı\nExec=sh -c 'printf \"%%s\" \"b=1\" > " + started + "' %U\n[Desktop Action x]\nName=No\nExec=false\n",
		"system/applications/c.desktop":      "[Desktop Entry]\nType=Application\nName=Not shown\nNoDisplay=true\nExec=false\n",
		"system/applications/d.desktop":      "[Desktop Entry]\nType=Application\nName=Another desktop's\nOnlyShowIn=KDE;\nExec=false\n",
		"system/applications/e.desktop":      "[Desktop Entry]\nType=Application\nName=İzle\nKeywords=film;video;\nExec=false\nIcon=player\n",
		"system/icons/hicolor/48x48/apps/.x": "",
		"user/applications/a.desktop":        "[Desktop Entry]\nType=Application\nName=Archiver\nExec=false\n",
		"user/unda-launcher.json":            `{"e.desktop": 2}`,
	} {
		path := filepath.Join(dir, name)
		if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	for k, v := range map[string]string{"XDG_DATA_HOME": dir + "/user", "XDG_DATA_DIRS": dir + "/system:" + dir + "/none", "XDG_CURRENT_DESKTOP": "GNOME", "LANG": "tr_TR.UTF-8"} {
		t.Setenv(k, v)
	}
	examples, _ := filepath.Abs("../examples/unui")
	src, err := os.ReadFile(filepath.Join(examples, "launcher.unda"))
	if err != nil {
		t.Fatal(err)
	}
	// what's found is printed on every search
	code := strings.NewReplacer(`"launcher.html"`, `"`+examples+`/launcher.html"`, `"launcher.css"`, `"`+examples+`/launcher.css"`,
		"    select(next, 0)\n", "    println(arrays.map(next.found, fn(a) { a.name }))\n    select(next, 0)\n").Replace(string(src))
	exe := buildUI(t, code)
	out, errOut := runUI(exe, "type i; type z; key ctrl+Backspace; type video izle; key ctrl+A; key Backspace; type tar; key Return")
	want := "[İzle, Archiver, Tarayıcı]\n[İzle, Archiver, Tarayıcı]\n[İzle]\n[İzle, Archiver, Tarayıcı]\n[İzle]\n[İzle, Archiver, Tarayıcı]\n[Tarayıcı]\n"
	if out != want || errOut != "" {
		t.Errorf("got\n%s%swant\n%s", out, errOut, want)
	}
	for i := 0; ; i++ {
		if got, _ := os.ReadFile(started); string(got) == "b=1" {
			break
		} else if i == 100 {
			t.Fatalf("not started, got %q", got)
		}
		time.Sleep(20 * time.Millisecond)
	}
	counts, _ := os.ReadFile(filepath.Join(dir, "user/unda-launcher.json"))
	if want := `{"b.desktop":1,"e.desktop":2}`; string(counts) != want {
		t.Errorf("counts are %s, want %s", counts, want)
	}
}

// clicks go to what's painted on top: by z-index, through boxes that only clip
// their own content, and not where an element is cut off
func TestUILayers(t *testing.T) {
	dir := t.TempDir()
	html := filepath.Join(dir, "a.html")
	if err := os.WriteFile(html, []byte(`<div class="list" onclick="hit('list')">
  <div class="row" u-for="i in rows">
    <div id="row${i}" class="under" onclick="hit('row')"></div>
    <div u-if="i == 0" class="menu" onclick="hit('menu')"><div id="item" class="item"></div></div>
  </div>
</div>
<div class="scroll"><div id="cut" class="deep" onclick="hit('cut')"></div></div>
<div id="behind" class="behind" onclick="hit('behind')"></div>
<div u-if="open"><div id="shade" class="shade" onclick="close"></div><div class="dialog"><button id="ok" onclick="hit('ok')">ok</button></div></div>
<button id="open" onclick="show">open</button>`), 0644); err != nil {
		t.Fatal(err)
	}
	css := filepath.Join(dir, "a.css")
	if err := os.WriteFile(css, []byte(`body { margin: 0 }
.list { height: 60px; overflow: hidden } .row { height: 20px } .under { height: 20px }
.menu { position: absolute; top: 20px; left: 100px; width: 200px; height: 120px; z-index: 1 } .item { height: 100px }
.scroll { position: relative; height: 40px; overflow: hidden } .deep { position: absolute; top: 30px; width: 40px; height: 40px }
.behind { height: 20px }
.shade { position: fixed; inset: 0; z-index: 10 } .dialog { position: fixed; top: 50%; left: 50%; z-index: 11 }`), 0644); err != nil {
		t.Fatal(err)
	}
	exe := buildUI(t, `import "unui" as unui
import "arrays" as arrays
import "process" as process
struct S { rows: array[int], open: bool, log: array[string] }
fn log(s: S, line: string) -> S { let mut t = s; t.log = arrays.append(t.log, line); t }
fn show(s: S) -> S { let mut t = s; t.open = true; t }
fn close(s: S) -> S { let mut t = log(s, "close"); t.open = false; t }
let win = unui.window("test", 400, 300)
unui.load_layout(win, process.args()[0])
unui.load_style(win, process.args()[1])
println(unui.run(win, S([0, 1, 2], false, []), {"hit": log, "show": show, "close": close}).log)
`)
	// row1 is under the menu, the list clips nothing of it. cut's center is
	// clipped away, what's there instead is behind. the shade covers row0
	out, errOut := runUI(exe, "click #row0; click #row1; click #item; click #cut; click #open; click #row0; click #open; click #ok", html, css)
	if want := "[row, menu, menu, behind, close, ok]\n"; out != want || errOut != "" {
		t.Errorf("got %s%swant %s", out, errOut, want)
	}
}

// a key press runs one handler: the closest around the focus, or else the last
// one for the window. what the key does in an input still happens
func TestUIKeys(t *testing.T) {
	dir := t.TempDir()
	html := filepath.Join(dir, "a.html")
	if err := os.WriteFile(html, []byte(`<div onkeydown.escape.window="hit('page')" onkeydown.ctrl.s.window="hit('save')" onkeydown.ctrl.shift.s.window="hit('save as')" onkeydown.?.window="hit('help')" onkeydown.ctrl.ş.window="hit('ş')">
  <form onsubmit="hit('submit')" onkeydown.escape="hit('form')" onkeydown.enter="hit('enter')">
    <input id="a" u-model="text" onkeydown.up="fill('abc')" onkeydown.backspace="fill('xyz')" onkeydown.down.prevent="fill('abc')" onkeydown.ctrl.enter.prevent="hit('send')" onkeydown.a.prevent="fill('A')">
  </form>
  <button id="b" onclick="hit('click')" onkeydown.delete="hit('delete')">b</button>
  <button disabled onkeydown.f5.window="hit('disabled')">c</button>
</div>
<div u-if="open"><p onkeydown.escape.window="close">dialog</p></div>`), 0644); err != nil {
		t.Fatal(err)
	}
	css := filepath.Join(dir, "a.css")
	if err := os.WriteFile(css, nil, 0644); err != nil {
		t.Fatal(err)
	}
	exe := buildUI(t, `import "unui" as unui
import "arrays" as arrays
import "process" as process
struct S { text: string, open: bool, log: array[string] }
fn hit(s: S, line: string) -> S { let mut t = s; t.log = arrays.append(t.log, line); t }
fn fill(s: S, text: string) -> S { let mut t = s; t.text = text; t }
fn close(s: S) -> S { let mut t = hit(s, "close"); t.open = false; t }
let win = unui.window("test", 400, 300)
unui.load_layout(win, process.args()[0])
unui.load_style(win, process.args()[1])
println(unui.run(win, S("", true, []), {"hit": hit, "fill": fill, "close": close}))
`)
	for _, c := range []struct{ script, text, log string }{
		{"key Escape; key Escape", "", "close, page"},
		{"key ctrl+S; key ctrl+shift+S; key S; key alt+S; key F5", "", "save, save as"},
		{"click #a; key Escape; key ctrl+S; key Return", "", "form, save, enter, submit"},
		{"key shift+?; key ctrl+?; key ctrl+ş; key ş", "", "help, ş"},
		{"click #a; key ctrl+Return; key a; type a; key b; type b; key Tab; key Return", "Ab", "send, click"},
		{"click #a; key Up; type d; key Backspace", "xy", ""},
		{"click #b; key Return; key Backspace; key Delete; key Escape", "", "click, click, delete, delete, close"},
	} {
		out, errOut := runUI(exe, c.script, html, css)
		open := !strings.Contains(c.log, "close")
		if want := fmt.Sprintf("S(text: %s, open: %t, log: [%s])\n", c.text, open, c.log); out != want || errOut != "" {
			t.Errorf("%s\ngot  %s%swant %s", c.script, out, errOut, want)
		}
	}
}

// images are scaled and rounded on a thread, a file that shows up or changes
// later is picked up with the next frame, and one that can't be shown is no error
func TestUIImages(t *testing.T) {
	dir := t.TempDir()
	html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
	if err := os.WriteFile(html, []byte(`<img src="${file}" alt="none" onclick="next">`), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(css, []byte("body { margin: 0 } img { display: block; width: 100px; height: 60px; object-fit: contain; border-radius: 30px }"), 0644); err != nil {
		t.Fatal(err)
	}
	solid := func(name string, c color.Color) {
		img := image.NewNRGBA(image.Rect(0, 0, 500, 300))
		draw.Draw(img, img.Bounds(), image.NewUniform(c), image.Point{}, draw.Src)
		f, err := os.Create(filepath.Join(dir, name))
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		if err := png.Encode(f, img); err != nil {
			t.Fatal(err)
		}
	}
	solid("red.png", color.NRGBA{255, 0, 0, 255})
	solid("new.png", color.NRGBA{0, 0, 255, 128})
	exe := buildUI(t, `import "unui" as unui
import "process" as process
struct S { file: string, dir: string }
fn next(s: S) -> S { process.run("mv", s.dir + "/new.png", s.dir + "/late.png"); s }
let args = process.args()
let win = unui.window("test", 200, 100)
unui.load_layout(win, args[0])
unui.load_style(win, args[1])
unui.run(win, S(args[2], args[3]), {"next": next})
`)
	at := func(shot string, x, y int) [3]byte {
		b, err := os.ReadFile(filepath.Join(dir, shot))
		if err != nil {
			t.Fatal(err)
		}
		le := binary.LittleEndian
		start, w, h, size := int(le.Uint32(b[10:])), int(le.Uint32(b[18:])), int(int32(le.Uint32(b[22:]))), int(le.Uint16(b[28:]))/8
		if h < 0 {
			h, y = -h, -h-1-y
		}
		p := b[start+(h-1-y)*((w*size+3)&^3)+x*size:]
		return [3]byte{p[2], p[1], p[0]}
	}
	white := [3]byte{255, 255, 255}
	if _, errOut := runUI(exe, "shot "+dir+"/a.bmp", html, css, "red.png", dir); errOut != "" {
		t.Error(errOut)
	}
	if mid, corner := at("a.bmp", 50, 30), at("a.bmp", 2, 2); mid != [3]byte{255, 0, 0} || corner != white {
		t.Errorf("red.png: middle %v, corner %v", mid, corner)
	}
	_, errOut := runUI(exe, "shot "+dir+"/a.bmp; click img; shot "+dir+"/b.bmp", html, css, "late.png", dir)
	if want := "unui: cannot show late.png: No such file or directory\n"; errOut != want {
		t.Errorf("got %swant %s", errOut, want)
	}
	if before, after := at("a.bmp", 70, 40), at("b.bmp", 70, 40); before != white || after[2] != 255 || after[0] < 120 || after[0] > 135 {
		t.Errorf("late.png: %v, then %v", before, after)
	}
}

// a u-virtual list builds only the rows in view, and those are exactly where
// they'd be if all of them were built
func TestUIVirtualLists(t *testing.T) {
	exe := buildUI(t, `import "unui" as unui
import "arrays" as arrays
import "process" as process
let args = process.args()
let win = unui.window("test", 500, 400)
unui.load_layout(win, args[0])
unui.load_style(win, args[1])
unui.run(win, {"rows": arrays.range(0, 1000), "kind": args[2]}, {"fewer": fn(s) { {"rows": [1, 2, 3], "kind": s.kind} }})
`)
	dir := t.TempDir()
	const layout = `<button id="fewer" onclick="fewer">x</button>
<div class="box ${kind}"><h3 id="top">top</h3><div class="row" u-for="i, r in rows" u-virtual id="r${i}"></div><h3 id="end">end</h3></div>`
	files := map[string]string{
		"some.html": layout,
		"all.html":  strings.Replace(layout, " u-virtual", "", 1),
		"a.css": `.box { height: 250px; overflow: auto } .row { margin: 3px 5px 6px; height: 20px } .row:first-child { height: 40px }
.column { display: flex; flex-direction: column; gap: 4px } .column .row { flex-shrink: 0 }
.grid { display: flex; flex-wrap: wrap; gap: 4px } .grid .row { width: 60px } .grid h3 { width: 100% }`,
	}
	for name, text := range files {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	for _, kind := range []string{"block", "column", "grid"} {
		for _, script := range []string{"dump", "scroll .box 1234; dump", "scroll .box 999999; dump", "scroll .box 999999; click #fewer; dump", "drag 485 60 485 180; dump"} {
			some, errOut := runUI(exe, script, filepath.Join(dir, "some.html"), filepath.Join(dir, "a.css"), kind)
			all, _ := runUI(exe, script, filepath.Join(dir, "all.html"), filepath.Join(dir, "a.css"), kind)
			if errOut != "" || !strings.Contains(some, "h3#end") {
				t.Fatalf("%s, %s: %s%s", kind, script, some, errOut)
			}
			boxes := map[string][4]float64{}
			parse := func(line string) (name string, b [4]float64) {
				fmt.Sscan(line, &name, &b[0], &b[1], &b[2], &b[3])
				return
			}
			for _, line := range strings.Split(all, "\n") {
				name, b := parse(line)
				boxes[name] = b
			}
			rows := 0
			for _, line := range strings.Split(strings.TrimSpace(some), "\n") {
				if strings.Contains(line, "#r") {
					rows++
				}
				name, b := parse(line)
				for k := range b {
					if math.Abs(b[k]-boxes[name][k]) > 0.05 {
						t.Errorf("%s, %s: %s, with all rows built %v", kind, script, line, boxes[name])
						break
					}
				}
			}
			if rows == 0 || rows > 80 {
				t.Errorf("%s, %s: %d rows built", kind, script, rows)
			}
		}
	}
}

// scroll_to moves no further than it has to, also to a row that isn't built.
// an input with autofocus gets the keys at once, and oninput sees the new text
func TestUIScrollTo(t *testing.T) {
	dir := t.TempDir()
	css := filepath.Join(dir, "a.css")
	if err := os.WriteFile(css, []byte("body { margin: 0 } input { display: block; box-sizing: border-box; height: 20px } #list { height: 100px; overflow: auto; border: 2px solid } #list div { height: 30px }"), 0644); err != nil {
		t.Fatal(err)
	}
	exe := buildUI(t, `import "unui" as unui
import "arrays" as arrays
import "process" as process
let args = process.args()
let win = unui.window("test", 200, 200, {"frame": false, "resizable": false})
unui.load_layout(win, args[0])
unui.load_style(win, args[1])
fn go(s) {
    match try_int(s.row) { ok(i) -> { unui.scroll_to(win, "#list", i) }, err(_) -> { if s.row != "" { unui.scroll_to(win, s.row, 0) } } }
    s
}
unui.run(win, {"rows": arrays.range(0, 500), "row": ""}, {"go": go})
`)
	for _, virtual := range []string{"", " u-virtual"} {
		html := filepath.Join(dir, "a.html")
		if err := os.WriteFile(html, []byte(`<input u-model="row" oninput="go" autofocus><div id="list"><div u-for="i in rows" id="r${i}"`+virtual+`></div></div>`), 0644); err != nil {
			t.Fatal(err)
		}
		// 2 is cut off at the bottom, then 1 is in view already, 40 is below, 39 in view, 4 above
		for script, want := range map[string]string{
			"dump":                                "r0 2.00 22.00",
			"type 3; dump":                        "r3 2.00 92.00",
			"type 3; key Backspace; type 1; dump": "r3 2.00 92.00",
			"type 40; dump":                       "r40 2.00 92.00",
			"type 40; key Backspace; dump":        "r4 2.00 22.00",
			"type 499; dump":                      "r499 2.00 92.00",
			"type 500; dump":                      "r0 2.00 22.00",
		} {
			out, errOut := runUI(exe, script, html, css)
			if !strings.Contains(out, "div#"+want+" ") || errOut != "" {
				t.Errorf("%s:%s: no %s in\n%.600s%s", script, virtual, want, out, errOut)
			}
		}
		if _, errOut := runUI(exe, "type #none", html, css); !strings.HasSuffix(errOut, "unui.scroll_to: nothing matches #none\n") {
			t.Errorf("got %s", errOut)
		}
		if _, errOut := runUI(exe, "type input", html, css); !strings.HasSuffix(errOut, "unui.scroll_to: there's no u-for directly in input\n") {
			t.Errorf("got %s", errOut)
		}
	}
}

// unda build puts the files into the program, so it runs without them.
// embedded files aren't watched, others still are read from disk
func TestUIEmbeds(t *testing.T) {
	cc := requireCC(t)
	if err := exec.Command("pkg-config", "--exists", "sdl3", "freetype2", "fontconfig", "libpng", "libjpeg").Run(); err != nil {
		t.Skip("SDL3, FreeType, fontconfig, libpng or libjpeg is not installed")
	}
	png, err := os.ReadFile("unui/wide.png")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	src := filepath.Join(dir, "src")
	files := map[string]string{
		"app.unda": `import "unui" as ui
let win = ui.window("test", 300, 200)
ui.load_layout(win, "pages/main.html")
win |> ui.load_style("empty.css")
ui.load_style(win, "main.css")
ui.run(win, {"n": 1}, {})
`,
		"pages/main.html": "<!-- <img src='no.png'> -->\n<p id=\"q\">\"çay\" ?? \\ ${1 + 1}</p>\n<img alt='a > b' id=\"i\" src='../a &amp; b.png'>",
		"main.css":        "body { margin: 0 } p { margin: 0; height: 30px } img { display: block }",
		"empty.css":       "",
		"a & b.png":       string(png),
	}
	write := func(name, text string) {
		path := filepath.Join(src, name)
		if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	for name, text := range files {
		write(name, text)
	}
	app, exe := filepath.Join(src, "app.unda"), filepath.Join(dir, "app")
	if err := compiler.Build(app, compiler.Options{Output: exe, CC: cc, Embed: true}); err != nil {
		t.Fatal(err)
	}
	with, errOut := runUI(exe, "dump")
	if errOut != "" || !strings.Contains(with, "img#i 0.00 30.00 ") || strings.Contains(with, "img#i 0.00 30.00 0.00") {
		t.Fatalf("got\n%s%s", with, errOut)
	}
	if err := os.Rename(src, src+"-gone"); err != nil {
		t.Fatal(err)
	}
	if without, errOut := runUI(exe, "dump"); without != with || errOut != "" {
		t.Errorf("without its files the program shows\n%s%swant\n%s", without, errOut, with)
	}

	// a file that isn't there stops the build at the place that names it
	src += "-gone"
	os.Remove(filepath.Join(src, "a & b.png"))
	os.Remove(filepath.Join(src, "main.css"))
	err = compiler.Build(filepath.Join(src, "app.unda"), compiler.Options{Output: exe, CC: cc, Embed: true})
	var diags *compiler.DiagnosticsError
	if !errors.As(err, &diags) {
		t.Fatalf("got %v", err)
	}
	var got []string
	for _, d := range diags.Program.Diagnostics {
		got = append(got, fmt.Sprintf("%s:%d:%d %s", filepath.Base(d.File), d.Line, d.Column, d.Message))
	}
	want := []string{"main.html:3:29 cannot embed pages/../a & b.png: no such file or directory", "app.unda:5:4 cannot embed main.css: no such file or directory"}
	if !reflect.DeepEqual(got, want) {
		t.Errorf("got %q\nwant %q", got, want)
	}
}

// what Chromium selects on the same page with the same mouse and keys. only
// the sides of the lines and the first letters are used, so fonts don't matter
func TestUISelection(t *testing.T) {
	exe := buildUI(t, `import "unui" as unui
import "process" as process
let args = process.args()
let win = unui.window("test", 500, 400)
unui.load_style(win, args[1])
unui.load_layout(win, args[0])
unui.run(win, {"v": "foo, bar baz_1 don't stop 3.14 a-b çay-ın", "gone": false}, {"drop": fn(s) { {"v": s.v, "gone": true} }})
`)
	dir := t.TempDir()
	html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
	if err := os.WriteFile(html, []byte(`<p id="a">Hello <strong>big</strong>
  world, don't 3.14 stop</p><ul><li>one</li><li>two</li></ul><div class="f"><span>left</span><span>right</span></div><p>x<br>y</p><div><button id="btn" onclick="drop">Btn</button></div><div class="n" id="n">nosel <span id="t">inner</span></div><div u-if="!gone">last</div><input id="i" u-model="v">`), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(css, []byte(`body { margin: 0; line-height: 20px } p, ul { margin: 10px 0; padding: 0 } li { list-style: none }
.f { display: flex; gap: 300px } button { display: block; padding: 0; border: 0; width: 100px; height: 20px; text-align: left }
.n { user-select: none } #t { user-select: text } #n { display: flex; gap: 200px } input { display: block; box-sizing: border-box; width: 450px; border: 0; padding: 0; height: 20px; margin-top: 5px }`), 0644); err != nil {
		t.Fatal(err)
	}
	// p 10-30, one 40, two 60, left and right 90, x 120, y 140, Btn 170, nosel 190, last 210, input 230
	const line, all = "Hello big world, don't 3.14 stop", "Hello big world, don't 3.14 stop\n\none\ntwo\nleft\nright\nx\ny\n\nBtn\ninner\nlast"
	const text, focus = "foo, bar baz_1 don't stop 3.14 a-b çay-ın", "press 449 240 1; "
	for script, want := range map[string]string{
		"drag 1 20 490 20":  line,
		"drag 490 20 1 20":  line,
		"drag 1 20 490 65":  line + "\n\none\ntwo",
		"drag 490 65 1 20":  line + "\n\none\ntwo",
		"key ctrl+A":        all,
		"press 1 20 2":      "Hello",
		"drag 1 232 490 20": "", // right above an input it's a selection in the input
		"press 1 240 1; drag 1 20 490 220; key ctrl+A": all,
		"drag 1 40 490 65; press 1 240 1; key ctrl+A":  text, // only the input that has the focus
		"press 1 20 4":                                      "", // single, double, triple, single
		"press 1 20 5":                                      "Hello",
		"press 1 20 3":                                      line,
		"key ctrl+A; press 1 20 1":                          "",
		"key ctrl+A; press 1 200 1":                         all, // user-select: none leaves it alone
		"drag 1 200 490 220":                                "",
		"drag 1 180 490 220":                                "", // neither does it start in a button
		"press 1 20 1; press 490 65 1 shift":                line + "\n\none\ntwo",
		"drag 1 20 490 220; click button":                   "", // the end is gone
		"drag 1 240 499 240":                                text,
		"drag 1 240 499 20":                                 "", // above the line is its start, below it its end
		"drag 1 240 1 260":                                  text,
		"press 1 240 2":                                     "foo",
		"press 1 240 3":                                     text,
		"key Tab; key Tab":                                  text,
		focus + "key ctrl+A":                                text,
		focus + "key ctrl+shift+Left":                       "ın",
		focus + "key shift+Left; key shift+Left":            "ın",
		focus + "key Home; key ctrl+shift+Right":            "foo",
		focus + "key shift+Home; key Left; key shift+Right": "f",
		focus + "key ctrl+A; key Right; key shift+Left":     "n",
		"press 1 20 3; key ctrl+C; press 1 240 3; key ctrl+V; key ctrl+A": line,
		"press 1 240 2; key ctrl+X; key End; key ctrl+V; key ctrl+A":      ", bar baz_1 don't stop 3.14 a-b çay-ınfoo",
		"press 1 240 2; type ş; key ctrl+A":                               "ş, bar baz_1 don't stop 3.14 a-b çay-ın",
		"press 1 240 1; key ctrl+Delete; key ctrl+Delete; key ctrl+A":     " bar baz_1 don't stop 3.14 a-b çay-ın",
		focus + "key ctrl+Backspace; key ctrl+Backspace; key ctrl+A":      "foo, bar baz_1 don't stop 3.14 a-b çay",
	} {
		if out, errOut := runUI(exe, script+"; selection", html, css); out != "["+want+"]\n" || errOut != "" {
			t.Errorf("%s:\ngot  %q %s\nwant %q", script, out, errOut, want)
		}
	}
	// holding the button of a double or triple click goes on by word or paragraph
	const hello, foo = "press 1 20 1; mouse down 1 20 2; ", "press 1 240 1; mouse down 1 240 2; "
	for script, want := range map[string]string{
		hello + "mouse move 490 20":                               line + "\n\n", // up to the next text
		hello + "mouse move 490 20; mouse move 1 20":              "Hello",
		hello + "mouse move 1 40":                                 line + "\n\none",
		"press 1 60 1; mouse down 1 60 2; mouse move 1 40":        "one\ntwo",
		"press 1 60 2; mouse down 1 60 3; mouse move 1 20":        line + "\n\none\ntwo",
		"press 1 20 2; mouse down 1 20 3; mouse move 1 40":        line + "\n\none",
		foo + "mouse move 449 240":                                text,
		foo + "mouse move 449 240; mouse move 1 240":              "foo",
		"press 449 240 1; mouse down 449 240 2; mouse move 1 240": text,
		"press 1 240 2; mouse down 1 240 3; mouse move 40 240":    text,
		hello + "mouse up 1 20; mouse move 1 60":                  "Hello",
	} {
		if out, errOut := runUI(exe, script+"; selection", html, css); out != "["+want+"]\n" || errOut != "" {
			t.Errorf("%s:\ngot  %q %s\nwant %q", script, out, errOut, want)
		}
	}
	// a mouse moves more often than the screen is redrawn, the selection must not lag behind
	out, _ := runUI(exe, "mouse down 1 20; moves 1 490 20; selection", html, css)
	if frames, sel, _ := strings.Cut(out, "\n"); sel != "["+line+"]\n" || len(frames) > 2 {
		t.Errorf("400 moves took %s frames and selected %q", frames, sel)
	}
	for keys, want := range map[string][]int{"key Home; |key ctrl+Right; ": {3, 4, 8, 14, 20, 25, 30, 32, 33, 34, 38, 39, 41}, "key End; |key ctrl+Left; ": {39, 38, 35, 33, 32, 31, 26, 21, 15, 9, 5, 3, 0}} {
		start, step, _ := strings.Cut(keys, "|")
		for i, at := range want {
			r := []rune(text)
			out, _ := runUI(exe, focus+start+strings.Repeat(step, i+1)+"type |; key ctrl+A; selection", html, css)
			if want := "[" + string(r[:at]) + "|" + string(r[at:]) + "]\n"; out != want {
				t.Errorf("%s %d times: got %q, want %q", step, i+1, out, want)
			}
		}
	}
}

// undo takes the steps Chromium takes, recorded with the same keys. the middle
// button pastes what was selected last
func TestUIUndo(t *testing.T) {
	exe := buildUI(t, `import "unui" as unui
import "process" as process
import "strings" as strings
let args = process.args()
let win = unui.window("test", 500, 400)
unui.load_style(win, args[1])
unui.load_layout(win, args[0])
unui.run(win, {"v": "start"}, {"upper": fn(s) { if strings.contains(s.v, "!") { {"v": strings.upper(s.v)} } else { s } }})
`)
	dir := t.TempDir()
	html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
	if err := os.WriteFile(html, []byte(`<input u-model="v" oninput="upper" autofocus><p>page</p>`), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(css, []byte(`body, p { margin: 0; line-height: 20px } input { display: block; box-sizing: border-box; width: 500px; height: 20px; border: 0; padding: 0 }`), 0644); err != nil {
		t.Fatal(err)
	}
	const undo, redo = "; key ctrl+Z", "; key ctrl+shift+Z"
	for script, want := range map[string]string{
		"type a; type b" + undo:                                 "start",
		"type a; type b" + undo + redo:                          "startab",
		"type a; type b" + undo + "; key ctrl+Y":                "startab",
		"type a; type b" + undo + redo + redo + undo + undo:     "start",
		"type a; key Backspace; key Backspace" + undo:           "starta",
		"type a; key Backspace; key Backspace" + undo + undo:    "start",
		"type a; type b; key Backspace; type d" + undo:          "startab",
		"key Backspace; type x" + undo:                          "start",
		"type a; key Left; type b" + undo:                       "starta",
		"type a" + undo + "; type b" + redo:                     "startb",
		"key ctrl+A; type x; type y" + undo:                     "start",
		"key ctrl+A; key ctrl+C; key ctrl+V; key ctrl+V" + undo: "start",
		"key ctrl+A; key ctrl+X" + undo:                         "start",
		"type a; type !" + undo:                                 "STARTA!", // a handler's text ends the history
		"type a; type !; type b" + undo:                         "STARTA!B",
		"press 1 30 2; mouse middle 499 10":                     "startpage",
		"press 1 30 2; mouse middle 499 10" + undo:              "start",
		"press 1 30 2; mouse middle 499 30":                     "start",
	} {
		if out, errOut := runUI(exe, script+"; press 1 10 3; selection", html, css); out != "["+want+"]\n" || errOut != "" {
			t.Errorf("%s: got %q %s, want %q", script, out, errOut, want)
		}
	}
}

// a selection outlives the rows it starts and ends in, and copies the ones
// between them that were never built. holding the mouse at an edge scrolls
func TestUISelectRows(t *testing.T) {
	exe := buildUI(t, `import "unui" as unui
import "arrays" as arrays
import "process" as process
let args = process.args()
let win = unui.window("test", 300, 200)
unui.load_style(win, args[1])
unui.load_layout(win, args[0])
unui.run(win, {"rows": arrays.range(0, 300), "off": 0}, {"drop": fn(s) { {"rows": arrays.range(0, 10), "off": 1} }})
`)
	dir := t.TempDir()
	html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
	if err := os.WriteFile(css, []byte(`body, p { margin: 0; line-height: 20px } #list { height: 100px; overflow: auto; margin-top: 30px } button { display: block; width: 20px; height: 10px }`), 0644); err != nil {
		t.Fatal(err)
	}
	rows := func(from, to int) string {
		var out []string
		for i := from; i <= to; i++ {
			out = append(out, fmt.Sprintf("row%d", i))
		}
		return strings.Join(out, "\n")
	}
	for _, virtual := range []string{"", " u-virtual"} {
		page := `<div id="list"><div u-for="i in rows"` + virtual + `>row${i}</div></div><p>after</p><button onclick="drop"></button>`
		if err := os.WriteFile(html, []byte(page), 0644); err != nil {
			t.Fatal(err)
		}
		for script, want := range map[string]string{
			"key ctrl+A; selection":       rows(0, 299) + "\nafter",
			"drag 1 40 299 80; selection": rows(0, 2),
			"press 1 40 1; scroll #list 4000; press 280 40 1 shift; selection":                    rows(0, 200),
			"press 280 40 1; scroll #list 4000; press 1 40 1 shift; selection":                    "\n" + rows(1, 199) + "\n",
			"scroll #list 4000; press 280 40 1; scroll #list 0; press 1 40 1 shift; selection":    rows(0, 200),
			"press 1 40 1; scroll #list 4000; press 290 140 1 shift; selection":                   rows(0, 299) + "\nafter",
			"press 1 40 1; scroll #list 2000; press 280 40 1 shift; scroll #list 4000; selection": rows(0, 100),
			"press 1 40 1; scroll #list 4000; press 280 40 1 shift; click button; selection":      "",
		} {
			if out, errOut := runUI(exe, script, html, css); out != "["+want+"]\n" || errOut != "" {
				t.Errorf("%s%s:\ngot  %.300q %s\nwant %.300q", script, virtual, out, errOut, want)
			}
		}
		// 4 pixels a frame at the bottom edge, all the way when it's held long enough
		held, errOut := runUI(exe, "mouse down 1 40; mouse move 290 114; wait 300; mouse up 290 114; selection", html, css)
		if n := strings.Count(held, "row"); n < 6 || n > 12 || !strings.HasPrefix(held, "[row0\nrow1\n") || errOut != "" {
			t.Errorf("%s: held at the edge selected %d rows\n%s", virtual, n, errOut)
		}
		if out, _ := runUI(exe, "mouse down 1 40; mouse move 290 190; wait 4000; mouse move 290 129; mouse up 290 129; selection", html, css); out != "["+rows(0, 299)+"]\n" {
			t.Errorf("%s: held below the list selected %.100q", virtual, out)
		}
		if out, _ := runUI(exe, "mouse down 1 100; mouse move 290 80; wait 200; mouse up 290 80; selection", html, css); out != "[\n]\n" {
			t.Errorf("%s: held inside selected %.100q", virtual, out)
		}
	}
}

// the second element of a page once had the same key as the page itself, and
// scrolling one scrolled the other
func TestUIScrollsApart(t *testing.T) {
	exe := buildUI(t, uiViewer)
	dir := t.TempDir()
	html, css := filepath.Join(dir, "a.html"), filepath.Join(dir, "a.css")
	if err := os.WriteFile(css, []byte(`body, p { margin: 0 } p { height: 350px } #list { height: 100px; overflow: auto } #list div { height: 900px }`), 0644); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 6; i++ {
		if err := os.WriteFile(html, []byte(strings.Repeat("<section></section>", i)+`<div id="list"><div></div></div><p></p>`), 0644); err != nil {
			t.Fatal(err)
		}
		if out, errOut := runUI(exe, "scroll #list 30; dump", html, css); !strings.Contains(out, "div#list 0.00 0.00 ") || !strings.Contains(out, "div 0.00 -30.00 ") || errOut != "" {
			t.Errorf("after %d elements:\n%s%s", i, out, errOut)
		}
	}
}

// background work gets copies: what it changes stays there, closures and
// buffers survive the trip, failures arrive as err
func TestUIBackgroundWork(t *testing.T) {
	dir := t.TempDir()
	html := filepath.Join(dir, "a.html")
	if err := os.WriteFile(html, []byte(`<button onclick="go">go</button>`), 0644); err != nil {
		t.Fatal(err)
	}
	exe := buildUI(t, `import "unui" as unui
import "arrays" as arrays
import "mem" as mem
import "process" as process
let base = [1, 2, 3]
let mut total = 10
let shared = mem.alloc(8)
mem.set_i32(shared, 0, 7)
fn counter() { let mut n = 100; fn() { n = n + 1; n } }
let next = counter()
fn fib(n: int) -> int { if n < 2 { n } else { fib(n - 1) + fib(n - 2) } }
fn work(n: int) {
    total = total + 5
    next()
    return [fib(n), total, next(), len(base), mem.get_i32(shared, 0)]
}
fn grow(n: int) {
    let mut xs = []
    for i in arrays.range(0, n) { xs = arrays.append(xs, {"k": "v${i}"}) }
    return [len(xs), xs[n - 1]]
}
fn bad(xs) { xs[10] }
fn closure(k) { let c = counter(); c(); fn() { c() + k + len(base) } }
fn buffer(n) { let b = mem.alloc(8); mem.set_i32(b, 4, n); b }
fn nested(x) { unui.start(win, fib, 1, "got") }
fn endless(n) { endless(n + 1) }
fn add(s, line: string) { let mut t = s; t["log"] = arrays.append(s["log"], line); t }
fn show(s, r) { add(s, "${r}") }
fn call(s, r) { match r { ok(f) -> add(s, "closure ${f()} ${f()}"), err(e) -> add(s, e) } }
fn read(s, r) { match r { ok(b) -> add(s, "buffer ${mem.get_i32(b, 4)}"), err(e) -> add(s, e) } }
fn go(s) {
    unui.start(win, work, 20, "show")
    unui.start(win, grow, 5000, "show")
    unui.start(win, bad, [1], "show")
    unui.start(win, closure, 5, "call")
    unui.start(win, buffer, 42, "read")
    unui.start(win, nested, 0, "show")
    unui.start(win, endless, 0, "show")
    unui.start(win, try_read_file, "/nope", "show")
    s
}
let win = unui.window("test", 300, 200)
unui.load_layout(win, process.args()[0])
unui.start(win, fib, 15, "show")
let last = unui.run(win, {"log": []}, {"go": go, "show": show, "call": call, "read": read})
for line in arrays.sort(last["log"]) { println(line) }
println(total, next(), mem.get_i32(shared, 0))
`)
	want := `buffer 42
closure 110 111
err(app.unda:22:16: index 10 out of range for an array of length 1)
err(app.unda:25:21: unui.start can't be used in background work)
err(app.unda:26:17: maximum call depth exceeded)
err(try_read_file failed for "/nope": open /nope: no such file or directory)
ok(610)
ok([5000, {k: v4999}])
ok([6765, 15, 102, 3, 7])
10 101 7
`
	out, errOut := runUI(exe, "click button; jobs", html)
	out = strings.ReplaceAll(out, filepath.Dir(exe)+"/", "")
	if out != want || errOut != "" {
		t.Errorf("got\n%s%swant\n%s", out, errOut, want)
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
