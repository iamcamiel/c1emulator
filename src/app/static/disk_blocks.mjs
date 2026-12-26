// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Worker-side immutable disk-block reader.
// Structure: request() constrains same-origin requests;
// synchronousFixtureManifest() and synchronousFixtureFetch() validate upstream
// responses. DiskBlocks caches immutable base sectors and bounds local overlay
// changes.
/** Worker-only sync upstream reads; mutable blocks never leave this instance. */
const basePath = "/fixture-blocks/v1";
const diskName = /^[a-z][a-z0-9-]{0,31}$/;
const versionName = /^[0-9a-f]{64}$/;
const natural = Number.isSafeInteger;

function request(path, responseType) {
  if (typeof WorkerGlobalScope === "undefined" || !(globalThis instanceof WorkerGlobalScope))
    throw new Error("Synchronous fixture transport is only available in a Web Worker");
  const expected = new URL(path, self.location.origin);
  const xhr = new XMLHttpRequest();
  xhr.open("GET", expected.href, false);
  xhr.responseType = responseType;
  xhr.send(null);
  if (xhr.status !== 200 || xhr.responseURL !== expected.href)
    throw Object.assign(new Error(`Block request rejected (${xhr.status})`),{status:xhr.status});
  return xhr;
}

export function synchronousFixtureManifest() {
  const xhr = request(basePath + "/manifest", "text");
  if (!(xhr.getResponseHeader("Content-Type") || "").startsWith("application/json"))
    throw new Error("Unexpected fixture manifest content type");
  return JSON.parse(xhr.responseText);
}

export function synchronousFixtureFetch(disk, version, first, count) {
  const xhr = request(`${basePath}/${disk}/${version}/${first}/${count}`, "arraybuffer");
  if (xhr.getResponseHeader("X-Fixture-Version") !== version ||
      xhr.getResponseHeader("Content-Type") !== "application/octet-stream")
    throw new Error("Unexpected fixture block version or content type");
  if (!(xhr.response instanceof ArrayBuffer)) throw new Error("Missing fixture block bytes");
  return new Uint8Array(xhr.response);
}

// Each worker has a bounded block cache. The base image version is immutable; reactor writes remain per-instance.
export class DiskBlocks {
  #entries = new Map();
  #upstream;
  #windows = new Map();
  #changed = new Map();
  #cacheWindows;
  #overlaySectors;
  #batch;

  constructor(manifest, {fetchBlock = synchronousFixtureFetch, cacheWindows = 8,
                         overlaySectors = 8192, sectorsPerWindow = 64} = {}) {
    if (manifest?.protocol !== 1 || !natural(manifest.maxSectorsPerRequest) ||
        manifest.maxSectorsPerRequest < 1 || manifest.maxSectorsPerRequest > 128 ||
        !manifest.disks || typeof manifest.disks !== "object" || Array.isArray(manifest.disks))
      throw new TypeError("Invalid fixture manifest");
    if (typeof fetchBlock !== "function" || !natural(cacheWindows) || cacheWindows < 1 ||
        !natural(overlaySectors) || overlaySectors < 0 ||
        !natural(sectorsPerWindow) || sectorsPerWindow < 1)
      throw new TypeError("Invalid disk-cache configuration");
    this.#upstream = fetchBlock;
    this.#cacheWindows = cacheWindows;
    this.#overlaySectors = overlaySectors;
    this.#batch = Math.min(sectorsPerWindow, manifest.maxSectorsPerRequest);
    for (const [disk, geometry] of Object.entries(manifest.disks)) {
      if (!geometry || !diskName.test(disk) || typeof geometry.version !== "string" ||
          !versionName.test(geometry.version) || geometry.sha256 !== geometry.version ||
          geometry.sectorSize !== 512 || !natural(geometry.sectorCount) ||
          geometry.sectorCount < 1 || geometry.sectorCount >= 1e9)
        throw new TypeError("Invalid fixture disk geometry/version");
      this.#entries.set(disk, Object.freeze({...geometry}));
    }
    if (!this.#entries.size) throw new TypeError("No fixture disks");
  }

  geometry(disk) {
    const g = this.#entries.get(disk);
    if (!g) throw new RangeError("Unknown fixture disk");
    return g;
  }

  #check(disk, offset, bytes) {
    const g = this.geometry(disk);
    if (!(bytes instanceof Uint8Array)) throw new TypeError("Expected Uint8Array");
    const length = g.sectorCount * g.sectorSize;
    if (!natural(offset) || offset < 0 || offset > length || bytes.length > length - offset)
      throw new RangeError("Disk transfer outside fixture geometry");
    return g;
  }

  #sector(disk, g, sector) {
    const overlayKey = `${disk}/${sector}`;
    if (this.#changed.has(overlayKey)) return this.#changed.get(overlayKey);
    const first = Math.floor(sector / this.#batch) * this.#batch;
    const cacheKey = `${disk}/${first}`;
    let bytes = this.#windows.get(cacheKey);
    if (bytes) {
      this.#windows.delete(cacheKey);
    } else {
      const count = Math.min(this.#batch, g.sectorCount - first);
      const response = this.#upstream(disk, g.version, first, count);
      if (!(response instanceof Uint8Array) || response.length !== count * g.sectorSize)
        throw new Error("Invalid aligned fixture response length");
      bytes = new Uint8Array(response);
    }
    this.#windows.set(cacheKey, bytes);
    if (this.#windows.size > this.#cacheWindows)
      this.#windows.delete(this.#windows.keys().next().value);
    const lo = (sector - first) * g.sectorSize;
    return bytes.subarray(lo, lo + g.sectorSize);
  }

  read(disk, offset, target) {
    const g = this.#check(disk, offset, target);
    let pos = 0;
    while (pos < target.length) {
      const sector = Math.floor(offset / g.sectorSize), start = offset % g.sectorSize;
      const count = Math.min(g.sectorSize - start, target.length - pos);
      target.set(this.#sector(disk, g, sector).subarray(start, start + count), pos);
      pos += count;
      offset += count;
    }
    return pos;
  }

  write(disk, offset, source) {
    const g = this.#check(disk, offset, source);
    if (!source.length) return 0;
    // Refuse the whole write before fetching any bytes if its overlay would
    // exceed the per-worker memory budget.
    let newSectors = 0;
    const first = Math.floor(offset / g.sectorSize);
    const last = Math.floor((offset + source.length - 1) / g.sectorSize);
    for (let s = first; s <= last; s++)
      if (!this.#changed.has(`${disk}/${s}`)) newSectors++;
    if (this.#changed.size + newSectors > this.#overlaySectors)
      throw new RangeError("Browser-only fixture overlay is full");
    const staged = [];
    let pos = 0;
    while (pos < source.length) {
      const sector = Math.floor(offset / g.sectorSize), start = offset % g.sectorSize;
      const count = Math.min(g.sectorSize - start, source.length - pos);
      const full = count === g.sectorSize;
      const bytes = full ? new Uint8Array(g.sectorSize) : new Uint8Array(this.#sector(disk, g, sector));
      bytes.set(source.subarray(pos, pos + count), start);
      staged.push([`${disk}/${sector}`, bytes]);
      pos += count;
      offset += count;
    }
    // A failed base read cannot leave a partial guest disk write.
    for (const [key, bytes] of staged) this.#changed.set(key, bytes);
    return pos;
  }
}
