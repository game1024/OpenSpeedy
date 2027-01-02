import { useSyncExternalStore } from "react";
import { invoke } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";
import { useSettings } from "./useSettings";
import { loadSettings, loadShortcutProfiles, setSetting } from "../store/settings";
import type { SettingsState } from "../store/settings";
import {
  diffRegistration,
  globalShortcuts,
  holdSpeedKey,
  registrationEntries,
  registrationSignature,
  resolveShortcuts,
  speedOverrides,
  type RegEntry,
  type ShortcutSlot,
  type SpeedValueKey,
} from "../shortcutProfile";

const PAD_PREFIX = "Pad:";

export function isGamepadShortcut(shortcut: string): boolean {
  return shortcut.startsWith(PAD_PREFIX);
}

/** Stored `Pad:LB+A` is shown as `LB+A`. Unlabeled buttons drop the vendor id. */
export function shortcutLabel(shortcut: string): string {
  const body = isGamepadShortcut(shortcut) ? shortcut.slice(PAD_PREFIX.length) : shortcut;
  return body.split("+").map(prettyToken).join("+");
}

function prettyToken(key: string): string {
  switch (key) {
    case "MouseLeft": return "LMB";
    case "MouseMiddle": return "MMB";
    case "MouseRight": return "RMB";
    case "Mouse4": return "MB4";
    case "Mouse5": return "MB5";
  }
  const raw = /^V[0-9A-F]{4}P[0-9A-F]{4}([BAH])(\d+)([A-Za-z]*)$/.exec(key);
  if (!raw) return key;
  if (raw[1] === "B") return `B${raw[2]}`;
  if (raw[1] === "A") return `Axis${raw[2]}`;
  return raw[3] || `Hat${raw[2]}`;
}

type PadHandler = (state: "Pressed" | "Released") => void;
const padHandlers = new Map<string, PadHandler>();
let padListening = false;

function ensurePadListener() {
  if (padListening) return;
  padListening = true;
  void listen<{ binding: string; state: "Pressed" | "Released" }>("gamepad-chord", (event) => {
    padHandlers.get(event.payload.binding)?.(event.payload.state);
  });
}

function remember(shortcut: string, ok: boolean) {
  _statusCache = { ..._statusCache, [shortcut]: ok };
  emit();
}

// ── Module-level store (useSyncExternalStore compatible) ────────────────────

let _statusCache: Record<string, boolean> = {};
const _statusListeners = new Set<() => void>();

function subscribe(callback: () => void) {
  _statusListeners.add(callback);
  return () => { _statusListeners.delete(callback); };
}

function getSnapshot(): Record<string, boolean> {
  return _statusCache;
}

function emit() {
  _statusListeners.forEach(fn => fn());
}

export function shortcutRegistered(shortcut: string): boolean | undefined {
  if (!shortcut) return undefined;
  return _statusCache[shortcut];
}

// ── Active registration (one list, for the foreground exe only) ────────────

let persistSpeed: (n: number) => void = (n) => { void setSetting("speed", n); };
let readNumber: (key: string) => number = () => 0;
let activeOverrides: Partial<Record<SpeedValueKey, number>> = {};

function speedOf(key: SpeedValueKey, fallback: number): number {
  const pinned = activeOverrides[key];
  if (typeof pinned === "number") return pinned;
  return readNumber(key) || fallback;
}

let chain: Promise<void> = Promise.resolve();
let primed = false;
let active: RegEntry[] = [];
let activeSig = "";
// Shortcuts currently held down, oldest first. Releasing the newest falls back
// to whichever hold shortcut is still down, so overlapping holds behave.
let heldChords: string[] = [];
let lastForeground = "";
let watching = false;
let suspended = 0;

function runSlot(slot: ShortcutSlot, phase: "press" | "release") {
  if (slot === "increaseSpeedShortcut" && phase === "press") {
    invoke<number | null>("bridge_get_speed").then(current => {
      const next = (current ?? 1) + speedOf("increaseSpeedStep", 0.5);
      invoke("bridge_set_speed", { factor: next });
      persistSpeed(next);
    });
    return;
  }
  if (slot === "decreaseSpeedShortcut" && phase === "press") {
    invoke<number | null>("bridge_get_speed").then(current => {
      const speed = current ?? 1;
      const next = Math.min(speed, Math.max(0.01, speed - speedOf("decreaseSpeedStep", 0.5)));
      invoke("bridge_set_speed", { factor: next });
      persistSpeed(next);
    });
    return;
  }
  if (slot === "resetSpeedShortcut" && phase === "press") {
    invoke("bridge_set_speed", { factor: 1.0 });
    persistSpeed(1);
    return;
  }
  if (slot.startsWith("gear") && phase === "press") {
    const speed = speedOf(slot.replace("Shortcut", "Speed") as SpeedValueKey, 1);
    invoke("bridge_set_speed", { factor: speed });
    persistSpeed(speed);
    return;
  }
  const holdSpeed = holdSpeedKey(slot);
  if (holdSpeed) {
    const factor = phase === "press" ? speedOf(holdSpeed, 2) : 1;
    invoke("bridge_set_speed", { factor });
    persistSpeed(factor);
  }
}

function onChord(entry: RegEntry, state: "Pressed" | "Released") {
  if (entry.conflict) return;
  if (entry.hold) {
    if (state === "Pressed") {
      heldChords = heldChords.filter(chord => chord !== entry.shortcut);
      heldChords.push(entry.shortcut);
      runSlot(entry.slot, "press");
      return;
    }
    const index = heldChords.indexOf(entry.shortcut);
    if (index === -1) return;
    heldChords.splice(index, 1);
    const previous = heldChords[heldChords.length - 1];
    const fallback = previous
      ? active.find(item => item.hold && item.shortcut === previous)
      : undefined;
    if (fallback) {
      runSlot(fallback.slot, "press");
    } else {
      heldChords = [];
      runSlot(entry.slot, "release");
    }
    return;
  }
  if (state === "Pressed") runSlot(entry.slot, "press");
}

async function registerChord(entry: RegEntry) {
  // Pad chords never reach raw input; gamepad.rs reports the edges and the
  // handler table here dispatches them.
  if (isGamepadShortcut(entry.shortcut)) {
    ensurePadListener();
    if (padHandlers.has(entry.shortcut)) {
      remember(entry.shortcut, false);
      return;
    }
    padHandlers.set(entry.shortcut, (state) => onChord(entry, state));
    remember(entry.shortcut, true);
    return;
  }
  // Keyboard chords are matched by the raw-input listener in Rust. The active
  // list is synced after every profile change; nothing is registered per key.
  remember(entry.shortcut, true);
}

async function unregisterChord(shortcut: string) {
  if (!shortcut) return;
  if (isGamepadShortcut(shortcut)) {
    padHandlers.delete(shortcut);
  }
  const { [shortcut]: _, ...rest } = _statusCache;
  _statusCache = rest;
  emit();
}

async function foregroundName(): Promise<string> {
  try {
    return (await invoke<string>("foreground_exe_name")) ?? "";
  } catch (e) {
    console.error("[shortcut] foreground", e);
    return lastForeground;
  }
}

async function applyActive(force: boolean) {
  const foreground = await foregroundName();
  const foregroundChanged = foreground !== lastForeground;
  if (primed && !force && !foregroundChanged && (suspended === 0 || active.length === 0)) return;

  if (suspended > 0) {
    for (const entry of active) await unregisterChord(entry.shortcut);
    active = [];
    activeSig = "";
    lastForeground = foreground;
    // Stop raw-input matching while a shortcut field is recording, otherwise
    // pressing a registered chord would also trigger its action.
    void invoke("set_raw_shortcuts", { shortcuts: [] }).catch(() => {});
    return;
  }

  const [settings, profiles] = await Promise.all([loadSettings(), loadShortcutProfiles()]);
  activeOverrides = speedOverrides(profiles, foreground);
  const next = registrationEntries(resolveShortcuts(globalShortcuts(settings), profiles, foreground));
  const nextSig = registrationSignature(next);
  // A chord another app holds fails to register. It is retried on the next sync or foreground change.
  const failed = active.filter(entry => _statusCache[entry.shortcut] === false);
  if (primed && nextSig === activeSig && failed.length === 0) {
    lastForeground = foreground;
    return;
  }

  if (heldChords.length > 0 && nextSig !== activeSig) {
    heldChords = [];
    invoke("bridge_set_speed", { factor: 1.0 });
    persistSpeed(1);
  }
  if (!primed) {
    padHandlers.clear();
    _statusCache = {};
    emit();
    primed = true;
  }
  for (const entry of failed) await unregisterChord(entry.shortcut);
  const diff = diffRegistration(active.filter(entry => !failed.includes(entry)), next);
  for (const shortcut of diff.remove) await unregisterChord(shortcut);
  for (const entry of diff.add) await registerChord(entry);
  active = next;
  activeSig = nextSig;
  lastForeground = foreground;
  // Hand the effective keyboard chords to the raw-input listener. Pad chords
  // are dispatched in JS and must not be sent.
  void invoke("set_raw_shortcuts", {
    shortcuts: next.filter(entry => !isGamepadShortcut(entry.shortcut)).map(entry => entry.shortcut),
  }).catch((e) => console.error("[shortcut] set_raw_shortcuts", e));
}

function enqueue(force: boolean): Promise<void> {
  const run = chain.then(() => applyActive(force), () => applyActive(force));
  chain = run.then(() => {}, () => {});
  return run;
}

/** Reload shortcuts for the current foreground window. */
export function syncShortcuts(): Promise<void> {
  return enqueue(true);
}

/** Drop hotkeys so a shortcut field can see a key that is already registered. */
export function suspendShortcuts(): Promise<void> {
  suspended++;
  return enqueue(true);
}

export function resumeShortcuts(): Promise<void> {
  if (suspended > 0) suspended--;
  return enqueue(true);
}

export function initShortcuts() {
  if (watching) return;
  watching = true;
  // Raw input is matched in Rust so chords still arrive while an exclusive
  // fullscreen game owns the keyboard. Look the chord up in the active profile.
  void listen<{ shortcut: string; state: "Pressed" | "Released" }>("shortcut-trigger", (event) => {
    const entry = active.find(item => item.shortcut === event.payload.shortcut);
    if (entry) onChord(entry, event.payload.state);
  });
  // Rust watches the foreground window. A webview timer stalls while the window sits in the tray.
  void listen("foreground-changed", () => { void enqueue(false); });
  void enqueue(true);
}

// ── Hook ────────────────────────────────────────────────────────────────────

export function useShortcut() {
  const { get, set } = useSettings();
  const shortcutStatus = useSyncExternalStore(subscribe, getSnapshot);
  persistSpeed = (n) => { void set("speed", n); };
  readNumber = (key) => {
    const value = get(key as keyof SettingsState);
    return typeof value === "number" ? value : 0;
  };

  return { init: initShortcuts, syncShortcuts, shortcutStatus };
}
