import { describe, expect, test } from 'claude-code/testing'

const CMD_META = {
  origin: { kind: 'composer' as const },
  presentation: { isFullscreen: true, columns: 96, rows: 26 },
}

const FULL_PANE_PROPS = {
  title: 'Claude Code · /doom',
  isFocused: true,
  bodyColumns: 96,
  placement: 'full' as const,
  scroll: { offset: 0, bodyRows: 24, atTop: true, atBottom: true },
  view: {},
}

describe('cc-doom', () => {
  test('registers /doom, renders fullscreen raster, forwards keys across reopen, and closes cleanly', async ($, on) => {
    const sent: string[] = []
    let closed = 0
    let openedArgs: string[] = []
    let readCount = 0
    let openArgs: Record<string, unknown> | undefined

    on('env.get', async (_$, e) => ({ value: e.name === 'HOME' ? '/tmp/test-home' : undefined }))
    on('fs.exists', async () => ({ value: true }))
    on('fs.list', async () => ({
      value: [{ name: 'freedoom1.wad', kind: 'file' as const, size: 100, mtimeMs: 0, isLink: false }],
    }))
    on('ui.open', async (_$, e) => {
      openArgs = e as Record<string, unknown>
      return { value: { isPlaced: true } }
    })
    on('ui.close', async () => ({ value: undefined }))
    on('process.open', async (_$, e) => {
      openedArgs = [...e.argv]
      readCount = 0
      return { value: { pid: 1234 } }
    })
    on('process.send', async (_$, e) => {
      sent.push(e.text)
      return { value: undefined }
    })
    on('process.close', async () => {
      closed += 1
      return { value: undefined }
    })
    on('process.read', async () => {
      readCount += 1
      if (readCount === 1) {
        return { value: { stream: 'stdout' as const, text: 'C raster\nT 0 0 raster\n' } }
      }
      await new Promise(() => {})
      return { value: { stream: 'stdout' as const, text: '' } }
    })

    // Start /doom with zero args
    const res = await $.command.run({ command: 'doom', args: '', ...CMD_META })
    expect(res.text).toContain('freedoom1.wad')
    expect(openArgs?.closeOnEscape).toBe(true)
    expect(openArgs?.placement).toBe('full')
    expect(openedArgs).toContain('/tmp/test-home/.local/share/cc-doom/cc-doom')

    // Mount Pane in terminal fullscreen (bodyColumns=96, bodyRows=24 -> 23 screen rows -> 61x23 4:3)
    const ui = await $.ui.mount({
      plugin: 'cc-doom',
      surface: 'terminal',
      component: 'Pane',
      requestId: 'doom',
      props: FULL_PANE_PROPS,
      viewport: { columns: 96, rows: 26, isFullscreen: true },
    })

    const raster = await ui.find({ type: 'Raster', key: 'screen' })
    expect(raster).toBeDefined()
    expect(sent.some(s => s.startsWith('S 61 23\n'))).toBe(true)

    // Send keys through Client module (including Shift+W and space)
    await ui.key({ key: 'W', shift: true, in: 'keys' })
    await ui.key({ key: ' ', in: 'keys' })
    await ui.key({ key: 'm', in: 'keys' })
    expect(sent).toContain('K w 1\n')
    expect(sent).toContain('K space 0\n')
    expect(sent).toContain('K m 0\n')

    // Stop cleanly
    const stopRes = await $.command.run({ command: 'doom', args: 'stop', ...CMD_META })
    expect(stopRes.text).toContain('stopped')
    expect(sent).toContain('Q\n')
    expect(closed).toBeGreaterThanOrEqual(1)

    await ui.unmount()

    // Reopen with /doom 2 (Freedoom Phase 2) and verify keys still arrive (no stale seq bug)
    sent.length = 0
    const res2 = await $.command.run({ command: 'doom', args: '2', ...CMD_META })
    expect(res2.text).toContain('freedoom2.wad')

    const ui2 = await $.ui.mount({
      plugin: 'cc-doom',
      surface: 'terminal',
      component: 'Pane',
      requestId: 'doom',
      props: FULL_PANE_PROPS,
      viewport: { columns: 96, rows: 26, isFullscreen: true },
    })
    await ui2.key({ key: 'right', in: 'keys' })
    expect(sent).toContain('K right 0\n')
    await ui2.unmount()
  })
})
