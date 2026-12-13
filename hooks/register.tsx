import type { CoreEngineInterface, Register } from 'claude-code'

type Engine = Pick<CoreEngineInterface, 'process' | 'ui'>
type Child = Awaited<ReturnType<Engine['process']['open']>>['token']
type RenderMode = 'raster' | 'pixel'

// Engine: doomgeneric (Chocolate Doom / id Software GPL-2.0) built under
// ~/.local/share/cc-doom.
// Assets: uses the player's own IWAD if present in ~/.local/share/cc-doom/wad/,
// otherwise Freedoom Phase 1 (`freedoom1.wad`) or Phase 2 (`freedoom2.wad`),
// both 100% open-source (BSD-3-Clause).
const IWADS = ['doom2.wad', 'doom.wad', 'doomu.wad', 'doom1.wad', 'plutonia.wad', 'tnt.wad']

const PANE = 'doom'
const RASTER_SCREEN = 'screen'
const IMG_SCREEN = 'imgscreen'

// Keys forwarded if the pane is ever rendered docked (non-full) via ui.key.
const DOCKED_KEYS = [
  'up', 'down', 'left', 'right',
  'return', 'escape', 'tab', 'backspace', 'space',
  ',', '.', '-', '=', '+', '`',
  '0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
  'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm',
  'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
  'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
  'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
  'f1', 'f2', 'f3', 'f4', 'f5', 'f6', 'f7', 'f8', 'f9', 'f10', 'f11', 'f12',
]

// One blank cell ([space, default fg, black bg] as 12 bytes = 16 base64 chars).
const BLANK_CELL = 'IAAAAAAAAAEAAAAA'

function blank(columns: number, rows: number): string {
  return BLANK_CELL.repeat(columns * rows)
}

// Fit inside the exact pane body dimensions, keeping authentic 4:3 CRT ratio
// (terminal cells are ~2:1 tall:wide so 4:3 is columns = rows * 8 / 3) unless
// toggled to wide fill (`v`).
function fit(
  roomColumns: number,
  roomRows: number,
  wide: boolean,
  renderMode: RenderMode,
): { columns: number; rows: number } {
  const colCap = renderMode === 'pixel' ? 255 : 512
  const rowCap = renderMode === 'pixel' ? 255 : 256
  const maxColumns = Math.max(20, Math.min(colCap, roomColumns))
  const maxRows = Math.max(8, Math.min(rowCap, roomRows))
  if (wide) return { columns: maxColumns, rows: maxRows }
  const columns = Math.min(maxColumns, Math.floor((maxRows * 8) / 3))
  const rows = Math.min(maxRows, Math.max(8, Math.round((columns * 3) / 8)))
  return { columns, rows }
}

function normalizeKey(rawKey: string, isShift: boolean): { key: string; shift: number } {
  let key = rawKey === ' ' ? 'space' : rawKey
  let shift = isShift ? 1 : 0
  if (key.length === 1 && key >= 'A' && key <= 'Z') {
    shift = 1
    key = key.toLowerCase()
  }
  return { key, shift }
}

async function getPaths($: Pick<CoreEngineInterface, 'env'>) {
  const userHome = await $.env.get('HOME')
  if (!userHome) return undefined
  const dataDir = `${userHome}/.local/share/cc-doom`
  const wadDir = `${dataDir}/wad`
  return {
    userHome,
    dataDir,
    bin: `${dataDir}/cc-doom`,
    wadDir,
    freedoom1: `${wadDir}/freedoom1.wad`,
    freedoom2: `${wadDir}/freedoom2.wad`,
  }
}

// Module-scoped session state (module reload ends child automatically).
let child: Child | undefined
let playing = ''
let size = { columns: 0, rows: 0 }
let mode: RenderMode = 'raster'
let modeOverride: RenderMode | undefined
let wideAspect = false
let autorun = false
let muted = false

let lastEpoch = 0
let lastKeySeq = 0

let lastRaster: { cols: number; rows: number; cells: string } | undefined
let lastPixel: { file: string; width: number; height: number; generation: number } | undefined
let pendingRaster: { cols: number; rows: number; cells: string } | undefined
let pendingPixel: { file: string; width: number; height: number; generation: number } | undefined
let blitting = false

async function pickWad(
  $: Pick<CoreEngineInterface, 'fs' | 'env'>,
  asked: string,
): Promise<string | undefined> {
  const p = await getPaths($)
  if (!p) return undefined
  const arg = asked.trim()
  if (arg === '1' || arg.toLowerCase() === 'freedoom1') return p.freedoom1
  if (arg === '2' || arg.toLowerCase() === 'freedoom2') {
    if (await $.fs.exists(p.freedoom2)) return p.freedoom2
    return p.freedoom1
  }
  const expanded = arg.replace(/^~(?=\/)/, p.userHome)
  if (expanded) return expanded
  const entries = await $.fs.list(p.wadDir).catch(() => [])
  const names = new Set(entries.map(entry => entry.name.toLowerCase()))
  const found = IWADS.find(name => names.has(name))
  return found ? `${p.wadDir}/${found}` : p.freedoom1
}

function buildHint(): string {
  if (!child) return 'Claude Code · stopped — run /doom'
  const flags: string[] = []
  if (autorun) flags.push('RUN')
  if (muted) flags.push('MUTE')
  if (wideAspect) flags.push('WIDE')
  if (mode === 'pixel') flags.push('HD')
  const badge = flags.length ? `[${flags.join('·')}] ` : ''
  return `Claude Code · ${badge}WASD/Arrows move · Space fire · E use · R run · M map · Q menu · G gamma · X mute · V wide · Esc close`
}

function resetFrameState() {
  size = { columns: 0, rows: 0 }
  lastRaster = undefined
  lastPixel = undefined
  pendingRaster = undefined
  pendingPixel = undefined
  lastEpoch = 0
  lastKeySeq = 0
}

function scheduleBlit($: Engine, token: Child) {
  if (blitting) return
  blitting = true
  void (async () => {
    try {
      while (child === token && (pendingRaster || pendingPixel)) {
        if (mode === 'pixel' && pendingPixel) {
          const frame = pendingPixel
          pendingPixel = undefined
          if (!size.columns || !size.rows) continue
          const res = await $.ui
            .blit({
              requestId: PANE,
              key: IMG_SCREEN,
              source: {
                file: frame.file,
                format: 'rgb',
                width: frame.width,
                height: frame.height,
                generation: frame.generation,
              },
              columns: size.columns,
              rows: size.rows,
            })
            .catch(() => ({ deny: 'error' }))
          if (res.deny && !res.deny.includes('size') && !res.deny.includes('mounted')) {
            mode = 'raster'
            modeOverride = 'raster'
            lastPixel = undefined
            if (child === token) {
              await $.process.send({ token, text: 'M raster\n' }).catch(() => undefined)
            }
            $.ui.invalidate('ui.render')
          } else if (!res.deny) {
            lastPixel = frame
          }
        } else if (pendingRaster) {
          const frame = pendingRaster
          pendingRaster = undefined
          if (frame.cols !== size.columns || frame.rows !== size.rows) continue
          const res = await $.ui
            .blit({
              requestId: PANE,
              key: RASTER_SCREEN,
              cells: frame.cells,
              columns: frame.cols,
              rows: frame.rows,
            })
            .catch(() => ({ deny: 'error' }))
          if (!res.deny) {
            lastRaster = frame
          }
        } else {
          pendingPixel = undefined
          pendingRaster = undefined
        }
      }
    } finally {
      blitting = false
    }
  })()
}

async function stopChild($: Engine) {
  const token = child
  child = undefined
  resetFrameState()
  if (!token) return
  await $.process.send({ token, text: 'Q\n' }).catch(() => undefined)
  await $.process.close({ token }).catch(() => undefined)
}

async function start($: Engine & Pick<CoreEngineInterface, 'env'>, wad: string) {
  if (child) return
  lastRaster = undefined
  lastPixel = undefined
  pendingRaster = undefined
  pendingPixel = undefined
  autorun = false
  muted = false
  mode = modeOverride ?? 'raster'

  const paths = await getPaths($)
  if (!paths) return
  const { token } = await $.process.open({ argv: [paths.bin, '-iwad', wad], cwd: paths.dataDir })
  child = token
  $.ui.invalidate('ui.render')
  if (size.columns && size.rows) {
    await $.process.send({ token, text: `S ${size.columns} ${size.rows}\n` }).catch(() => undefined)
  }
  if (mode === 'pixel') {
    await $.process.send({ token, text: 'M pixel\n' }).catch(() => undefined)
  }

  // Dedicated non-blocking stdout drain loop: never stalls on ui.blit().
  void (async () => {
    let pending = ''
    try {
      for (;;) {
        const piece = await $.process.read({ token })
        if ('exit' in piece) break
        if (piece.stream !== 'stdout' || !('text' in piece)) continue
        pending += piece.text
        const end = pending.lastIndexOf('\n')
        if (end < 0) continue
        const lines = pending.slice(0, end).split('\n')
        pending = pending.slice(end + 1)

        let latestF: string | undefined
        let latestI: string | undefined
        let needRender = false

        for (const line of lines) {
          if (!line) continue
          const tag = line[0]
          if (tag === 'F') {
            latestF = line
          } else if (tag === 'I') {
            latestI = line
          } else if (tag === 'C') {
            const cap = line.slice(2).trim()
            if (!modeOverride && cap === 'pixel' && mode !== 'pixel') {
              mode = 'pixel'
              needRender = true
              await $.process.send({ token, text: 'M pixel\n' }).catch(() => undefined)
            }
          } else if (tag === 'T') {
            const parts = line.split(' ')
            const nextAuto = parts[1] === '1'
            const nextMute = parts[2] === '1'
            if (nextAuto !== autorun || nextMute !== muted) {
              autorun = nextAuto
              muted = nextMute
              needRender = true
            }
          }
        }

        if (latestI && mode === 'pixel') {
          const [, file, w, h, gen] = latestI.split(' ')
          if (file && w && h && gen) {
            pendingPixel = { file, width: Number(w), height: Number(h), generation: Number(gen) }
            scheduleBlit($, token)
          }
        } else if (latestF && mode === 'raster') {
          const [, c, r, cells] = latestF.split(' ')
          if (cells && c && r) {
            pendingRaster = { cols: Number(c), rows: Number(r), cells }
            scheduleBlit($, token)
          }
        }

        if (needRender && child === token) {
          $.ui.invalidate('ui.render')
        }
      }
    } finally {
      if (child === token) {
        child = undefined
        resetFrameState()
        // Player quit from inside DOOM's own menu: close the pane cleanly.
        await $.ui.close({ id: PANE }).catch(() => undefined)
      }
    }
  })()
}

async function handleKey($: Engine, rawKey: string, shift: number) {
  if (!child) return
  const key = rawKey === ' ' ? 'space' : rawKey
  if (key === 'v' && shift === 0) {
    wideAspect = !wideAspect
    $.ui.invalidate('ui.render')
    return
  }
  await $.process.send({ token: child, text: `K ${key} ${shift}\n` }).catch(() => undefined)
}

export const register: Register = on => {
  on('session.start', async ($, e, next) => {
    await $.command.register({
      name: 'doom',
      description: 'Play DOOM in fullscreen with audio',
    })
    return next(e)
  })

  on('command.run', { command: 'doom' }, async ($, e) => {
    const arg = e.args.trim()
    const lower = arg.toLowerCase()

    if (lower === 'stop' || lower === 'quit') {
      await stopChild($)
      await $.ui.close({ id: PANE }).catch(() => undefined)
      return { text: 'DOOM stopped.' }
    }

    const paths = await getPaths($)
    if (!paths) {
      return { text: 'HOME is not set, so cc-doom cannot locate ~/.local/share/cc-doom.' }
    }
    if (!(await $.fs.exists(paths.bin))) {
      return { text: `Could not find ${paths.bin}. Run ./install.sh to build it.` }
    }

    const wad = await pickWad($, arg)
    if (!wad || !(await $.fs.exists(wad))) {
      return { text: `No WAD found at ${wad ?? paths.wadDir}. Run ./install.sh or put an IWAD in ~/.local/share/cc-doom/wad/.` }
    }

    if (child && wad !== playing) {
      await stopChild($)
    }

    playing = wad
    const name = wad.split('/').pop() ?? wad

    await $.ui.open({
      id: PANE,
      title: `Claude Code · /doom (${name})`,
      placement: 'full',
      focus: true,
      closeOnEscape: true,
      holdToasts: true,
      backgroundColor: '#000000',
    })

    await start($, wad)
    return {
      text: `Playing ${name}. Press Esc to close DOOM and return to Claude Code.`,
    }
  })

  on('ui.close', async ($, e, next) => {
    if (e.id === PANE) {
      await stopChild($).catch(() => undefined)
    }
    return next(e)
  })

  on('ui.key', { component: 'Pane', requestId: PANE, key: DOCKED_KEYS }, async ($, e) => {
    const { key, shift } = normalizeKey(e.key, Boolean(e.shift))
    await handleKey($, key, shift)
    return {}
  })

  // Keys from the Client while the pane fills the window (no ui.key there).
  on('ui.message', { component: 'Pane', requestId: PANE }, async ($, e) => {
    const data = e.data as { epoch?: number; keys?: { seq: number; key: string; shift?: number }[] }
    if (data.epoch && data.epoch !== lastEpoch) {
      lastEpoch = data.epoch
      lastKeySeq = 0
    }
    for (const item of data.keys ?? []) {
      if (item.seq <= lastKeySeq) continue
      lastKeySeq = item.seq
      await handleKey($, item.key, item.shift ?? 0)
    }
    return {}
  })

  on('ui.render', { component: 'Pane', requestId: PANE }, async ($, e) => {
    const { Box, Text } = $.ui.resolve(e)
    if (e.surface !== 'terminal') return <Text>DOOM runs on the terminal surface.</Text>
    const { Raster, Image, Client } = $.ui.resolve(e)

    // Use the exact inner dimensions Claude Code gave this pane body — never overflow or scroll.
    const bodyCols = Math.max(20, e.props.bodyColumns || (e.viewport?.columns ?? 80) - 2)
    const bodyRows = Math.max(9, e.props.scroll?.bodyRows || (e.viewport?.rows ?? 24) - 2)
    const screenRows = Math.max(8, bodyRows - 1) // 1 exact non-wrapping row for the hint bar

    const want = fit(bodyCols, screenRows, wideAspect, mode)
    const resized = want.columns !== size.columns || want.rows !== size.rows
    if (resized) {
      size = want
      lastRaster = undefined
      if (child) {
        await $.process.send({ token: child, text: `S ${size.columns} ${size.rows}\n` }).catch(() => undefined)
      }
    } else if (child && !lastRaster && mode === 'raster') {
      await $.process.send({ token: child, text: 'R\n' }).catch(() => undefined)
    }

    const screen =
      mode === 'pixel' ? (
        <Image
          key={IMG_SCREEN}
          columns={size.columns}
          rows={size.rows}
          source={
            lastPixel
              ? {
                  file: lastPixel.file,
                  format: 'rgb',
                  width: lastPixel.width,
                  height: lastPixel.height,
                  generation: lastPixel.generation,
                }
              : { rgba: 'AAAA/w==', width: 1, height: 1 }
          }
          alt="DOOM"
        />
      ) : (
        <Raster
          key={RASTER_SCREEN}
          columns={size.columns}
          rows={size.rows}
          cells={
            lastRaster && lastRaster.cols === size.columns && lastRaster.rows === size.rows
              ? lastRaster.cells
              : blank(size.columns, size.rows)
          }
        />
      )

    return (
      <Box flexDirection="column" alignItems="center" width={bodyCols}>
        {screen}
        <Client key="keys" module="./keys.tsx" props={buildHint()} width={bodyCols} autoFocus />
      </Box>
    )
  })
}
