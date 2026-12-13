import type { ClientModule } from 'claude-code'

// Runs on the drawing thread: captures keyboard input while the pane has focus
// and forwards batched key events to the hooks module with a per-mount epoch so
// reopening the pane never drops keys.
type KeyMsg = { seq: number; key: string; shift: number }
type Tracker = { epoch: number; seq: number; recent: KeyMsg[] }

const trackers = new WeakMap<object, Tracker>()

function getTracker(surface: object): Tracker {
  let t = trackers.get(surface)
  if (!t) {
    t = { epoch: Math.floor(Math.random() * 1_000_000_000) + 1, seq: 0, recent: [] }
    trackers.set(surface, t)
  }
  return t
}

const Keys: ClientModule<string> = (hint, surface) => {
  const tracker = getTracker(surface)
  surface.onKey(event => {
    let key = event.key === ' ' ? 'space' : event.key
    let shift = event.shift ? 1 : 0
    if (key.length === 1 && key >= 'A' && key <= 'Z') {
      shift = 1
      key = key.toLowerCase()
    }
    if (event.ctrl) {
      key = `ctrl+${key}`
    }
    tracker.seq += 1
    tracker.recent = [...tracker.recent, { seq: tracker.seq, key, shift }].slice(-16)
    surface.post({ epoch: tracker.epoch, keys: tracker.recent })
  })
  const { Text } = surface.elements

  return (
    <Text dimColor wrap="truncate">
      {hint}
    </Text>
  )
}

export default Keys
