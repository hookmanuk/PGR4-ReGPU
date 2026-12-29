"use strict"
// The launcher's page: state from the host (Bridge.cs) drawn; every change saved back to settings.ini.

const $ = (id) => document.getElementById(id)
let state = null
let nextId = 1
const pending = new Map()

// ---- host calls

// (host: wwwroot/host.js, the window's message channel)
if (host) host.addEventListener("message", (e) => {
  const m = e.data
  const p = pending.get(m.id)
  if (!p) return
  pending.delete(m.id)
  m.ok ? p.resolve(m.result) : p.reject(new Error(m.error))
})

function call(cmd, args) {
  if (!host) return Promise.reject(new Error("Not running inside the launcher."))
  const id = nextId++
  return new Promise((resolve, reject) => {
    pending.set(id, { resolve, reject })
    host.postMessage({ id, cmd, args })
  })
}

// ---- helpers

function el(tag, cls, text) {
  const e = document.createElement(tag)
  if (cls) e.className = cls
  if (text !== undefined) e.textContent = text
  return e
}
function size(bytes) {
  if (bytes >= 1073741824) return (bytes / 1073741824).toFixed(2) + " GB"
  if (bytes >= 1048576) return (bytes / 1048576).toFixed(1) + " MB"
  return Math.max(1, Math.round(bytes / 1024)) + " KB"
}
function toast(text, good) {
  const t = $("toast")
  t.textContent = text
  t.className = "toast" + (good ? " good" : "")
  t.hidden = false
  clearTimeout(toast.timer)
  toast.timer = setTimeout(() => { t.hidden = true }, 5000)
}
function confirmBox(title, text, yes) {
  return askBox(title, text, yes).then((v) => v !== null)
}
// The same dialog with a text box (opts.input: its starting text) or a list (opts.options: [{value, name}]):
// resolves to what was entered or picked, or null when cancelled.
function askBox(title, text, yes, opts) {
  opts = opts || {}
  return new Promise((resolve) => {
    $("confirm-title").textContent = title
    $("confirm-text").textContent = text
    $("confirm-yes").textContent = yes || "OK"
    $("confirm").querySelector("[data-choice=no]").textContent = opts.no || "Cancel"
    const input = $("confirm-input"), select = $("confirm-select")
    input.hidden = opts.input === undefined
    select.hidden = !opts.options
    if (!input.hidden) input.value = opts.input
    if (opts.options) fill(select, opts.options, opts.options.length ? opts.options[0].value : "")
    const box = $("confirm")
    box.hidden = false
    if (!input.hidden) { input.focus(); input.select() }
    const done = (ok) => {
      box.hidden = true
      input.onkeydown = null
      resolve(!ok ? null : !input.hidden ? input.value.trim() : opts.options ? select.value : true)
    }
    input.onkeydown = (e) => { if (e.key === "Enter") done(true); if (e.key === "Escape") done(false) }
    box.onclick = (e) => {
      const c = e.target.dataset && e.target.dataset.choice
      if (!c && e.target !== box) return
      done(c === "yes")
    }
  })
}
async function guarded(fn) {
  try { return await fn() } catch (e) { toast(e.message) }
}

// ---- tooltips: any element with data-tip, shown after a short hover

let tipTimer = 0
let tipFor = null
document.addEventListener("mouseover", (e) => {
  const t = e.target.closest && e.target.closest("[data-tip]")
  if (t === tipFor) return
  hideTip()
  if (!t) return
  tipFor = t
  tipTimer = setTimeout(() => showTip(t), 450)
})
document.addEventListener("mousedown", hideTip)
document.addEventListener("scroll", hideTip, true)
function showTip(t) {
  const tip = $("tooltip")
  tip.textContent = t.dataset.tip
  tip.hidden = false
  const r = t.getBoundingClientRect()
  const w = tip.offsetWidth, h = tip.offsetHeight
  let x = r.left + Math.min(r.width / 2, 120) - 20
  let y = r.bottom + 8
  if (y + h > innerHeight - 8) y = r.top - h - 8
  x = Math.max(8, Math.min(x, innerWidth - w - 8))
  tip.style.left = x + "px"
  tip.style.top = y + "px"
  requestAnimationFrame(() => tip.classList.add("on"))
}
function hideTip() {
  clearTimeout(tipTimer)
  tipFor = null
  const tip = $("tooltip")
  tip.classList.remove("on")
  tip.hidden = true
}

// ---- tabs

$("tabs").onclick = (e) => {
  const b = e.target.closest("button")
  if (!b) return
  for (const t of $("tabs").children) t.classList.toggle("on", t === b)
  for (const p of ["play", "graphics", "profiles", "controls", "photos", "settings"]) $("page-" + p).hidden = p !== b.dataset.tab
  // The Controls tab streams live input only while it's shown.
  call("controls.active", b.dataset.tab === "controls").catch(() => {})
  // Leaving Controls: it may have changed the wheel settings, which this page saves with the rest.
  const left = $("tabs").dataset.shown
  $("tabs").dataset.shown = b.dataset.tab
  if (b.dataset.tab === "photos") loadPhotos()
  else if (b.dataset.tab === "profiles") loadProfiles()
  else if (b.dataset.tab !== "controls" && (b.dataset.tab !== "play" || left === "controls")) refresh()
}

// ---- drawing

function fill(select, items, value) {
  select.replaceChildren()
  for (const it of items) {
    const o = el("option", "", it.name)
    o.value = String(it.value)
    select.append(o)
  }
  select.value = String(value)
  if (select.selectedIndex < 0 && select.options.length) select.selectedIndex = select.options.length - 1
}

function render() {
  const s = state, set = s.settings, o = s.options
  $("version").textContent = "Version " + s.version + " · native PC port"

  const chips = $("chips")
  chips.replaceChildren()
  const chip = (cls, text, tip) => { const c = el("span", "chip " + cls); c.append(el("span", "dot"), text); if (tip) c.dataset.tip = tip; chips.append(c) }
  chip(s.checks.game ? "ok" : "bad", s.checks.game ? "Game files" : "Game files missing", "The game built from your disc, in the install's game folder.")
  chip(s.checks.update ? "ok" : "bad", s.checks.update ? "Title update" : "No title update", "The title update the game needs to start, in Documents\\pgr4\\update.")
  $("tu-add").hidden = s.checks.update
  const zeroCopyTip = "Fast memory sharing between the game and your GPU (Direct3D 12 zero-copy). The game found it could not use it, so it copies data every frame: lower performance and hitches. Updating Windows and your GPU driver usually fixes it (Windows 11 23H2 or newer with a 2024 or newer driver works best)."
  if (s.system && !s.system.zeroCopy) chip("warn", "Reduced performance", zeroCopyTip)
  chip(s.checks.running ? "warn" : "ok", s.checks.running ? "Game running" : "Not running")

  // play and graphics pages
  fill($("msaa"), o.msaa, set.msaa)
  fill($("anisotropy"), o.anisotropy, set.anisotropy)
  fill($("language"), o.languages.map((l) => ({ value: l.id, name: l.name })), set.language)
  $("lang-note").textContent = o.missingLanguages.length
    ? `Your disc also has ${o.missingLanguages.join(", ")} text. Those can't be picked yet.` : ""
  for (const k of ["skipIntro", "lowPerformance", "threadPinning", "vr", "roadBumps", "motionBlur", "hdTextures", "fxaa"]) $(k).classList.toggle("on", !!set[k])
  // HD textures: only with a pack the game can read. The setting itself is kept, so the pack works once it is there.
  const hd = s.hdPack, hdOk = !!(hd && hd.ok)
  $("hdTextures").disabled = !hdOk
  $("hdTextures").classList.toggle("on", hdOk && set.hdTextures)
  $("hdSub").textContent = hdOk ? "Pack found" : hd ? "textures_hd.pak can't be used" : "textures_hd.pak not found"
  const hdAbout = "Sharper roads, and slightly crisper buildings, on the desktop and in VR. Takes up to 3 GB more video memory."
  $("hdRow").dataset.tip = hdOk ? `HD file found: ${hd.path}\n\n${hdAbout}`
    : hd ? `HD file found, but it isn't a texture pack the game can read: ${hd.path}\n\nIt may be an unfinished download. Until it's replaced, this can't be turned on.`
    : `HD file not found, so this can't be turned on.\n\n${hdAbout} They need the HD texture pack made for PGR4 2026, a separate 6.5 GB download. Put textures_hd.pak in one of these folders:\n${s.paths.exe}\n${s.paths.user}`
  $("vrScaleRow").hidden = !set.vr
  $("vrScaleRow").style.display = set.vr ? "" : "none"
  $("vrScale").value = set.vrScale
  showVrScale(set.vrScale)
  $("hudScaleRow").hidden = !set.vr
  $("hudScaleRow").style.display = set.vr ? "" : "none"
  $("hudScale").value = set.hudScale
  showHudScale(set.hudScale)
  $("hudDistanceRow").hidden = !set.vr
  $("hudDistanceRow").style.display = set.vr ? "" : "none"
  $("hudDistance").value = set.hudDistance
  showHudDistance(set.hudDistance)

  const lang = o.languages.find((l) => l.id === set.language)
  $("summary").innerHTML = ""
  const line = (label, value) => { const d = el("div"); d.append(label + ": "); d.append(el("b", "", value)); $("summary").append(d) }
  line("Profile", set.profile || "Player")
  line("VR", set.vr ? "on" : "off")
  if (set.vr) {
    line("VR resolution", set.vrScale + "%")
    line("HUD", `${set.hudScale}%, ${set.hudDistance} cm away`)
  }
  line("Anti-aliasing", (o.msaa.find((m) => m.value === set.msaa) || { name: "Off" }).name)
  if (set.fxaa) line("FXAA", "on")
  line("Language", lang ? lang.name : "English")
  line("Intro", set.skipIntro ? "skipped" : "plays")

  const cl = $("checklist")
  cl.replaceChildren()
  const item = (ok, text) => { const d = el("div", "check-item " + (ok ? "ok" : "bad")); d.append(el("span", "dot"), text); cl.append(d) }
  item(s.checks.exe, s.checks.exe ? "pgr4.exe found" : "pgr4.exe is missing from this install")
  if (s.system && !s.system.zeroCopy)
    item(false, `Your PC may get reduced performance and hitches: the game can't share memory with your GPU. Update Windows and your GPU driver (you have ${s.system.os}${s.system.driver ? ", driver " + s.system.driver : ""})`)
  item(s.checks.game, s.checks.game ? "Game files ready" : "Game files missing: run the installer again")
  item(s.shaders.exists, s.shaders.exists ? `Shaders compiled (${s.shaders.shaders.toLocaleString()})` : "First start compiles shaders (a few minutes)")
  if (s.dlc.length) item(true, `${s.dlc.filter((d) => d.enabled).length} of ${s.dlc.length} DLC packs on`)
  $("launch").disabled = !s.checks.exe || !s.checks.game || s.checks.running
  $("launch").textContent = s.checks.running ? "Running" : "Play"

  // settings page
  const st = $("shader-stats")
  st.replaceChildren()
  const stat = (n, l) => { const d = el("div", "stat"); d.append(el("div", "n", n), el("div", "l", l)); st.append(d) }
  stat(s.shaders.exists ? s.shaders.shaders.toLocaleString() : "0", "compiled shaders")
  stat(s.shaders.exists ? size(s.shaders.bytes) : "-", "on disk")
  stat(s.shaders.built ? new Date(s.shaders.built).toLocaleDateString() : "-", "pipelines saved")
  stat(s.shaders.exists ? "Ready" : "Empty", "state")
  $("shaders-delete").disabled = !s.shaders.exists || s.checks.running
  $("shaders-rebuild").disabled = s.checks.running || !s.checks.exe

  const dl = $("dlc")
  dl.replaceChildren()
  if (!s.dlc.length) dl.append(el("div", "empty", "No DLC installed. Add DLC to bring in the car and track packs."))
  for (const p of s.dlc) {
    const it = el("div", "item" + (p.enabled ? "" : " off"))
    const main = el("div", "main")
    main.append(el("div", "title", p.name), el("div", "meta", size(p.bytes)))
    const sw = el("button", "switch" + (p.enabled ? " on" : ""))
    sw.dataset.tip = p.enabled ? "On: the game loads this pack. Click to switch it off (it's kept in dlc-disabled)." : "Off: kept, not loaded. Click to switch it on."
    sw.onclick = () => guarded(async () => { state = await call("dlc.toggle", { id: p.id, enabled: !p.enabled }); render() })
    it.append(main, sw)
    dl.append(it)
  }
  $("dlc-add").disabled = s.checks.running

  const f = $("folders")
  f.replaceChildren()
  for (const [k, v] of [["Install", s.paths.root], ["User data", s.paths.user]]) f.append(el("div", "k", k), el("div", "v", v))
}

// ---- settings changes

function current() {
  return { ...state.settings }
}
let saveTimer = 0
function change(patch) {
  Object.assign(state.settings, patch)
  render()
  clearTimeout(saveTimer)
  saveTimer = setTimeout(() => guarded(async () => { state = await call("save", state.settings); render() }), 250)
}
$("msaa").onchange = (e) => change({ msaa: +e.target.value })
// The eye size the game will use (vr.cpp Preinit does the same sum), from the headset's size as the game last found it.
function showVrScale(v) {
  const h = state && state.options.vrHeadset
  if (!h) {
    $("vrScaleText").textContent = `${v}% of the headset's size (pixels shown after your first VR run)`
    return
  }
  const side = (want, most) => Math.min(Math.floor(want * v / 100 + 0.5), most) & ~1
  const w = side(h.width, h.maxWidth), t = side(h.height, h.maxHeight)
  $("vrScaleText").textContent = `${v}%: ${w} \u00d7 ${t} per eye (${(w * t / 1e6).toFixed(1)} million pixels)`
}
function showHudScale(v) { $("hudScaleText").textContent = `${v}%: map, speed and position in the race` }
$("hudScale").oninput = (e) => showHudScale(+e.target.value)
$("hudScale").onchange = (e) => change({ hudScale: +e.target.value })
function showHudDistance(v) { $("hudDistanceText").textContent = v < 100 ? `${v} cm in front of you` : `${(v / 100).toFixed(1)} m in front of you` }
$("hudDistance").oninput = (e) => showHudDistance(+e.target.value)
$("hudDistance").onchange = (e) => change({ hudDistance: +e.target.value })
$("vrScale").oninput = (e) => showVrScale(+e.target.value)
$("vrScale").onchange = (e) => change({ vrScale: +e.target.value })
$("anisotropy").onchange = (e) => change({ anisotropy: +e.target.value })
$("language").onchange = (e) => change({ language: +e.target.value })
for (const k of ["skipIntro", "lowPerformance", "threadPinning", "vr", "roadBumps", "motionBlur", "hdTextures", "fxaa"]) $(k).onclick = () => change({ [k]: !state.settings[k] })

// ---- actions

$("launch").onclick = () => guarded(async () => {
  const status = $("status")
  $("launch").disabled = true
  status.className = "status"
  status.textContent = state.shaders.exists ? "Starting…" : "Starting: the first start compiles shaders behind the loading screen (a few minutes)."
  try {
    await call("launch", { settings: current() })
    status.className = "status done"
    status.textContent = "Game started."
    setTimeout(refresh, 2500)
  } catch (e) {
    status.className = "status error"
    status.textContent = e.message
    $("launch").disabled = false
  }
})

$("shaders-delete").onclick = () => guarded(async () => {
  if (!await confirmBox("Delete the shader cache?", "The next start compiles every shader again (a few minutes behind the loading screen). Saves and settings are kept.", "Delete")) return
  state = await call("shaders.delete")
  render()
  toast("Shader cache deleted.", true)
})
$("shaders-rebuild").onclick = () => guarded(async () => {
  if (!await confirmBox("Rebuild the shader cache?", "The cache is deleted and the game starts to compile it again. Let it run: after the loading screen there can be up to a minute of black screen while pipelines build.", "Rebuild")) return
  state = await call("shaders.rebuild")
  render()
  toast("Game started: compiling shaders.", true)
})
async function addPackages(cmd, what) {
  const r = await call(cmd)
  state = r.state
  render()
  if (r.errors && r.errors.length) toast(r.errors.join(" "))
  else if (r.added) toast(`${r.added} ${what}${r.added > 1 ? "s" : ""} installed. ${r.added > 1 ? "They appear" : "It appears"} in the game next time it starts.`, true)
}
$("dlc-add").onclick = () => guarded(() => addPackages("dlc.add", "package"))
for (const b of document.querySelectorAll("[data-open]")) b.onclick = () => guarded(() => call("open", b.dataset.open))

// ---- profiles: each one's saves and backups (Profiles.cs)

let profiles = null
let profileSel = null
async function loadProfiles() {
  await guarded(async () => { profiles = await call("profiles.list"); renderProfiles() })
}
function selectedProfile() { return profiles && profiles.profiles.find((p) => p.name === profileSel) }
function when(d) { return d ? new Date(d).toLocaleString() : "never" }
function renderProfiles() {
  const ps = profiles.profiles
  if (!ps.some((p) => p.name === profileSel)) profileSel = (ps.find((p) => p.active) || ps[0] || {}).name || null
  const list = $("prof-list")
  list.replaceChildren()
  if (!ps.length) list.append(el("div", "empty", "No profiles yet. Play once, or make one with New."))
  for (const p of ps) {
    const it = el("button", "item pick" + (p.name === profileSel ? " on" : ""))
    const main = el("div", "main")
    const title = el("div", "title", p.name)
    if (p.active) title.append(el("span", "badge-on", "Playing"))
    main.append(title, el("div", "meta", `${p.photos} photo${p.photos === 1 ? "" : "s"} · ${size(p.bytes)} · ${p.lastPlayed ? new Date(p.lastPlayed).toLocaleDateString() : "never played"}`))
    it.append(main)
    it.onclick = () => { profileSel = p.name; renderProfiles() }
    list.append(it)
  }

  const p = selectedProfile()
  const running = profiles.running
  $("prof-title").textContent = p ? p.name : "Profile"
  $("prof-active").hidden = !(p && p.active)
  const info = $("prof-info")
  info.replaceChildren()
  if (p) for (const [k, v] of [["Last played", when(p.lastPlayed)], ["Photos", String(p.photos)], ["Size", size(p.bytes)], ["XUID", p.xuid]])
    info.append(el("div", "k", k), el("div", "v", v))
  for (const id of ["prof-use", "prof-backup", "prof-duplicate", "prof-rename", "prof-export", "prof-merge", "prof-delete"]) $(id).disabled = !p
  for (const id of ["prof-duplicate", "prof-rename", "prof-merge", "prof-delete", "prof-import", "prof-import360"]) if (running) $(id).disabled = true
  $("prof-use").disabled = !p || p.active
  $("prof-merge").disabled = !p || running || ps.length < 2
  $("prof-status").textContent = running ? "The game is running: close it to change profiles." : ""


  const bl = $("prof-backups")
  bl.replaceChildren()
  if (!profiles.backups.length) bl.append(el("div", "empty", "No backups yet."))
  for (const b of profiles.backups) {
    const it = el("div", "item")
    const main = el("div", "main")
    main.append(el("div", "title", b.profile), el("div", "meta", `${when(b.made)} · ${size(b.bytes)}`))
    const restore = el("button", "ghost small", "Restore")
    restore.dataset.tip = "Puts this backup back. The profile's current save is backed up first."
    restore.disabled = running
    restore.onclick = () => guarded(async () => {
      if (!await confirmBox(`Restore ${b.profile}?`, `The ${b.profile} profile goes back to this backup from ${when(b.made)}. Its current save is backed up first.`, "Restore")) return
      const r = await call("profiles.restore", { file: b.file })
      profiles = r.state; profileSel = r.name; renderProfiles()
      toast(`${r.name} restored.`, true)
    })
    it.append(main, restore)
    bl.append(it)
  }
}
async function profileCall(cmd, args, done) {
  await guarded(async () => {
    const r = await call(cmd, args)
    if (r && r.profiles) profiles = r
    else if (r && r.state) profiles = r.state
    renderProfiles()
    if (done) toast(typeof done === "function" ? done(r) : done, true)
  })
}
$("prof-new").onclick = async () => {
  const name = await askBox("New profile", "A name of up to 15 characters.", "Create", { input: "" })
  if (name) { await profileCall("profiles.create", { name }, `${name} created. Pick "Play as this profile" to start it.`); profileSel = name; renderProfiles() }
}
$("prof-use").onclick = () => profileCall("profiles.use", { name: profileSel }, `Playing as ${profileSel} from now on.`).then(refresh)
$("prof-backup").onclick = () => profileCall("profiles.backup", { name: profileSel }, `${profileSel} backed up.`)
$("prof-duplicate").onclick = async () => {
  const newName = await askBox(`Duplicate ${profileSel}`, "The copy's name. It gets the whole career, garage, liveries and photos.", "Duplicate", { input: profileSel.slice(0, 12) + " 2" })
  if (newName) { await profileCall("profiles.duplicate", { name: profileSel, newName }, `${newName} created.`); profileSel = newName; renderProfiles() }
}
$("prof-rename").onclick = async () => {
  const newName = await askBox(`Rename ${profileSel}`, "The new name. Its saves keep working.", "Rename", { input: profileSel })
  if (newName && newName !== profileSel) { const old = profileSel; profileSel = newName; await profileCall("profiles.rename", { name: old, newName }, `Renamed to ${newName}.`); refresh() }
}
$("prof-export").onclick = () => guarded(async () => { if (await call("profiles.export", { name: profileSel })) toast("Profile exported.", true) })
$("prof-import").onclick = () => guarded(async () => {
  const r = await call("profiles.import", {})
  if (!r) return
  profiles = r.state; profileSel = r.name; renderProfiles()
  toast(`${r.name} imported.`, true)
})
$("prof-import360").onclick = () => guarded(async () => {
  const r = await call("profiles.import360", {})
  if (!r) return
  profiles = r.state; profileSel = r.name; renderProfiles()
  toast(`${r.name} imported from the Xbox 360 save.`, true)
})
$("tu-add").onclick = () => guarded(async () => {
  state = await call("tu.add")
  render()
  if (state.checks.update) toast("Title update installed.", true)
})
$("prof-merge").onclick = async () => {
  const others = profiles.profiles.filter((p) => p.name !== profileSel).map((p) => ({ value: p.name, name: `${p.name} (${p.photos} photo${p.photos === 1 ? "" : "s"})` }))
  const from = await askBox(`Merge photos into ${profileSel}`, "Copies another profile's saved photos into this one (the other profile keeps them too). Careers and garages can't be merged: each is one encrypted save.", "Copy photos", { options: others })
  if (from) await profileCall("profiles.mergePhotos", { from, into: profileSel }, (r) => `${r.copied} photo${r.copied === 1 ? "" : "s"} copied.`)
}
$("prof-delete").onclick = async () => {
  if (!await confirmBox("Are you sure you want to delete this profile?", `${profileSel}: its career, garage, liveries and photos are deleted. A backup is made first, so you can restore it from the Backups list.`, "Delete")) return
  await profileCall("profiles.delete", { name: profileSel }, "Deleted (a backup was kept).")
  refresh()
}
$("prof-backups-open").onclick = () => guarded(() => call("profiles.openBackups"))

// ---- photos (Photo Mode saves, read straight from the profiles folder)

let photos = []
let photoId = null
async function loadPhotos() {
  await guarded(async () => {
    photos = await call("photos.list")
    if (!photos.some((p) => p.id === photoId)) photoId = photos.length ? photos[0].id : null
    renderPhotos()
  })
}
function renderPhotos() {
  $("photo-count").textContent = photos.length ? String(photos.length) : ""
  const t = $("thumbs")
  t.replaceChildren()
  if (!photos.length) t.append(el("div", "empty", "Nothing saved yet."))
  for (const p of photos) {
    const b = el("button", "thumb" + (p.id === photoId ? " on" : ""))
    const img = el("img")
    img.src = p.url
    img.loading = "lazy"
    img.alt = p.name
    b.append(img, el("span", "", p.name))
    b.onclick = () => { photoId = p.id; renderPhotos() }
    t.append(b)
  }
  const p = photos.find((x) => x.id === photoId)
  const v = $("viewer")
  if (p) {
    let img = v.querySelector("img")
    if (!img) { img = el("img"); v.replaceChildren(img) }
    if (img.src !== p.url) img.src = p.url
    img.alt = p.name
    $("photo-title").textContent = p.name
    $("photo-meta").textContent = `${p.profile} · ${new Date(p.taken).toLocaleString()} · ${size(p.bytes)}`
  } else {
    v.replaceChildren(el("div", "empty", "No photos yet. In a race, pause and pick Photo Mode, take a shot and save it."))
    $("photo-title").textContent = "Photos"
    $("photo-meta").textContent = ""
  }
  for (const k of ["photo-copy", "photo-save", "photo-reveal"]) $(k).disabled = !p
}
function stepPhoto(d) {
  const i = photos.findIndex((p) => p.id === photoId)
  if (i < 0) return
  const n = photos[Math.max(0, Math.min(photos.length - 1, i + d))]
  if (n && n.id !== photoId) { photoId = n.id; renderPhotos(); document.querySelector(".thumb.on")?.scrollIntoView({ block: "nearest" }) }
}
document.addEventListener("keydown", (e) => {
  if ($("page-photos").hidden || !$("confirm").hidden) return
  if (e.key === "ArrowLeft" || e.key === "ArrowUp") { stepPhoto(-1); e.preventDefault() }
  if (e.key === "ArrowRight" || e.key === "ArrowDown") { stepPhoto(1); e.preventDefault() }
  if (e.key === "c" && e.ctrlKey && photoId) $("photo-copy").click()
})
// A photo as a PNG, drawn from its JPEG (served by the launcher under photos/).
async function pngOf(id) {
  const p = photos.find((x) => x.id === id)
  const img = new Image()
  img.src = p.url
  await img.decode()
  const c = document.createElement("canvas")
  c.width = img.naturalWidth
  c.height = img.naturalHeight
  c.getContext("2d").drawImage(img, 0, 0)
  return new Promise((resolve, reject) => c.toBlob((b) => b ? resolve(b) : reject(new Error("Couldn't convert the photo.")), "image/png"))
}
async function base64Of(blob) {
  const bytes = new Uint8Array(await blob.arrayBuffer())
  let s = ""
  for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode(...bytes.subarray(i, i + 0x8000))
  return btoa(s)
}
$("photo-copy").onclick = () => guarded(async () => {
  await navigator.clipboard.write([new ClipboardItem({ "image/png": pngOf(photoId) })])
  toast("Photo copied to the clipboard.", true)
})
$("photo-save").onclick = () => guarded(async () => {
  const file = await call("photos.saveAs", photoId)
  if (!file) return
  const png = file.toLowerCase().endsWith(".png") ? await base64Of(await pngOf(photoId)) : null
  await call("photos.write", { id: photoId, file, png })
  toast("Photo saved.", true)
})
$("photo-reveal").onclick = () => guarded(() => call("photos.reveal", photoId))
$("photos-folder").onclick = () => guarded(() => call("photos.reveal", null))

async function refresh() {
  await guarded(async () => { state = await call("state"); render() })
}

refresh()
setInterval(() => { if (!document.hidden && $("confirm").hidden && !["SELECT", "INPUT"].includes(document.activeElement.tagName)) refresh() }, 5000)
