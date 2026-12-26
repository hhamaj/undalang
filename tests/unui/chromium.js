// writes the boxes Chromium gives the cases in this directory, run with
//   electron tests/unui/chromium.js
// text.html stays out, its boxes depend on the installed fonts. compare that
// one by hand with --text
const { app, BrowserWindow } = require("electron")
const fs = require("fs"), path = require("path")

app.commandLine.appendSwitch("hide-scrollbars")
const size = { width: 500, height: 400 }
app.whenReady().then(async () => {
  const text = process.argv.includes("--text")
  for (const file of fs.readdirSync(__dirname).filter(f => f.endsWith(".html"))) {
    const name = file.slice(0, -5)
    if ((name === "text") !== text) continue
    const read = ext => fs.readFileSync(path.join(__dirname, name + ext), "utf8")
    const win = new BrowserWindow({ ...size, useContentSize: true, show: false, frame: false })
    const page = `<!DOCTYPE html><html><head><meta charset="utf-8"><base href="file://${__dirname}/"><style>${read(".css")}</style></head><body>${read(".html")}</body></html>`
    const out = path.join(app.getPath("temp"), "unda-ui-case.html")
    fs.writeFileSync(out, page)
    await win.loadFile(out)
    const boxes = await win.webContents.executeJavaScript(`(() => {
      const lines = [innerWidth + "x" + innerHeight]
      const walk = (e, depth) => {
        if (["HEAD", "BR"].includes(e.tagName)) return
        const r = e.getClientRects()[0] || e.getBoundingClientRect()
        const n = v => v.toFixed(2)
        lines.push("  ".repeat(depth) + e.tagName.toLowerCase() + (e.id ? "#" + e.id : "") + " " + [r.x, r.y, r.width, r.height].map(n).join(" "))
        for (const c of e.children) walk(c, depth + 1)
      }
      walk(document.documentElement, 0)
      return lines.join("\\n") + "\\n"
    })()`)
    if (text) process.stdout.write(boxes)
    else fs.writeFileSync(path.join(__dirname, name + ".boxes"), boxes)
    win.destroy()
  }
  app.quit()
})
app.on("window-all-closed", () => {})
