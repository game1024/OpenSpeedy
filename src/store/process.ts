import { Store } from "@tauri-apps/plugin-store";

let _store: Store | null = null;
let pendingWrite = Promise.resolve();

async function getStore() {
  if (!_store) _store = await Store.load("process.json");
  return _store;
}

/** Get the list of process names marked for acceleration. */
export async function getAcceleratedNames(): Promise<string[]> {
  const store = await getStore();
  const names = await store.get<string[]>("names");
  return names ?? [];
}

function updateAcceleratedNames(update: (names: string[]) => string[]) {
  const write = pendingWrite.then(async () => {
    const store = await getStore();
    const names = await getAcceleratedNames();
    const next = update(names);
    if (next === names) return;
    await store.set("names", next);
    await store.save();
  });
  pendingWrite = write.catch(() => {});
  return write;
}

/** Remember process names for the next time they start. */
export function addAcceleratedNames(names: readonly string[]) {
  return updateAcceleratedNames(current => {
    const existing = new Set(current.map(name => name.toLowerCase()));
    const added = [...new Set(names.map(name => name.toLowerCase()))].filter(name => !existing.has(name));
    return added.length ? [...current, ...added] : current;
  });
}

/** Remove a process name from the acceleration list. Comparison ignores case. */
export function removeAcceleratedName(name: string) {
  const key = name.trim().toLowerCase();
  return updateAcceleratedNames(names => {
    const next = names.filter(item => item.trim().toLowerCase() !== key);
    return next.length === names.length ? names : next;
  });
}

/** Check if a process name is in the acceleration list. */
export async function isAcceleratedName(name: string): Promise<boolean> {
  const names = await getAcceleratedNames();
  return names.includes(name);
}

/** Replace the entire list. */
export function setAcceleratedNames(names: string[]) {
  return updateAcceleratedNames(() => names);
}
