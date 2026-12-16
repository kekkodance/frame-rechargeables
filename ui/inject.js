/*
 * inject.js - Injects a native "Battery Chemistry" (Alkaline / Ni-MH) dropdown
 * into Steam Frame's Settings -> Controller -> Steam Frame Controllers page.
 *
 * Supports both Webpack-based SteamUI (window.webpackChunksteamui) and
 * Vite/ESM-based SteamUI (<script type="module"> / <link rel="modulepreload">).
 * Uses zero hardcoded module IDs, chunk hashes, or CSS hashes.
 */
(function () {
  "use strict";

  const INITIAL_CHEM = "__INITIAL_CHEMISTRY__";

  if (!window.__frameRechargeablesListeners) {
    window.__frameRechargeablesListeners = new Set();
  }

  window.__frameRechargeablesUpdateFromHost = function (val) {
    const clean = val === "alkaline" ? "alkaline" : "nimh";
    window.__frameRechargeablesChemistry = clean;
    for (const fn of window.__frameRechargeablesListeners) {
      try {
        fn(clean);
      } catch (_) {}
    }
  };

  if (window.__frameRechargeablesInstalled) {
    window.__frameRechargeablesUpdateFromHost(INITIAL_CHEM);
    return;
  }
  window.__frameRechargeablesChemistry = INITIAL_CHEM === "alkaline" ? "alkaline" : "nimh";
  window.__frameRechargeablesInstalled = true;

  const LOG = "[frame-rechargeables-ui]";
  let wpReq = null;
  let ReactMod = null;
  let DropdownItemComp = null;
  let SafeBoundaryComp = null;
  let esmScanPromise = null;
  let esmScanPending = false;
  let esmScanPendingDropdownOnly = true;
  let jsxHooked = false;
  let installed = false;
  let perfObs = null;

  const patchedJsxMods = new WeakSet();
  const checkedFns = new WeakSet();
  const wrappedMap = new WeakMap();
  const knownEsmUrls = new Set();
  const scannedEsmUrls = new Set();
  const failedEsmCounts = new Map();
  const dropdownWaiters = new Set();

  function disconnectPerfObserver() {
    if (perfObs) {
      try {
        perfObs.disconnect();
      } catch (_) {}
      perfObs = null;
    }
  }

  function maybeDisconnectPerfObserver() {
    if (installed && DropdownItemComp) {
      disconnectPerfObserver();
    }
  }

  function isJsModuleUrl(u) {
    const origin = window.location.origin;
    if (!u || !u.startsWith(origin + "/") || u.includes("/localization/")) {
      return false;
    }
    let path = u.slice(origin.length);
    const q = path.indexOf("?");
    if (q !== -1) path = path.slice(0, q);
    const h = path.indexOf("#");
    if (h !== -1) path = path.slice(0, h);
    return path.endsWith(".js") || path.endsWith(".mjs");
  }

  function recordEsmUrl(u) {
    if (isJsModuleUrl(u)) {
      if (!knownEsmUrls.has(u)) {
        knownEsmUrls.add(u);
        return true;
      }
    }
    return false;
  }

  try {
    if (typeof performance !== "undefined" && typeof performance.setResourceTimingBufferSize === "function") {
      performance.setResourceTimingBufferSize(2000);
    }
    if (typeof PerformanceObserver === "function") {
      perfObs = new PerformanceObserver(function (list) {
        let added = false;
        for (const entry of list.getEntries()) {
          if (recordEsmUrl(entry && entry.name)) {
            added = true;
          }
        }
        if (added && dropdownWaiters.size > 0 && !DropdownItemComp) {
          triggerEsmScan(true);
        }
      });
      perfObs.observe({ type: "resource", buffered: true });
    }
  } catch (_) {}

  function captureWebpackRequire() {
    if (wpReq) return wpReq;
    const chunk = window.webpackChunksteamui;
    if (!Array.isArray(chunk)) return null;
    try {
      chunk.push([[999987654], {}, (req) => { wpReq = req; }]);
    } catch (err) {
      console.error(LOG, "Failed to capture webpack require:", err);
    }
    return wpReq;
  }

  function isReactObject(exp) {
    return (
      exp &&
      (typeof exp === "object" || typeof exp === "function") &&
      typeof exp.createElement === "function" &&
      typeof exp.useState === "function" &&
      typeof exp.useEffect === "function"
    );
  }

  function isJsxRuntimeObject(exp) {
    if (!exp || typeof exp !== "object") return false;
    if (typeof exp.jsx === "function" && typeof exp.jsxs === "function") return true;
    if (typeof exp.jsx === "function" && Object.keys(exp).length === 1) return true;
    return false;
  }

  function isDropdownItemFn(v) {
    if (typeof v !== "function") return false;
    let src = "";
    try {
      src = Function.prototype.toString.call(v);
    } catch (_) {
      return false;
    }
    return (
      src.includes("dropDownControlRef") &&
      src.includes("childrenContainerWidth") &&
      src.includes("bottomSeparator")
    );
  }

  function setDropdownItem(fn) {
    if (DropdownItemComp) return;
    DropdownItemComp = fn;
    console.log(LOG, "Found native DropdownItem component");
    for (const cb of dropdownWaiters) {
      try {
        cb(fn);
      } catch (_) {}
    }
    dropdownWaiters.clear();
    maybeDisconnectPerfObserver();
  }

  function inspectExportsForDropdown(exp) {
    if (DropdownItemComp || !exp || typeof exp !== "object") return false;
    let keys;
    try {
      keys = Object.keys(exp);
    } catch (_) {
      return false;
    }
    for (const k of keys) {
      let v;
      try {
        v = exp[k];
      } catch (_) {
        continue;
      }
      if (isDropdownItemFn(v)) {
        setDropdownItem(v);
        return true;
      }
    }
    return false;
  }

  function iterWebpackCachedExports(req) {
    const out = [];
    if (!req.c) return out;
    for (const mod of Object.values(req.c)) {
      const exp = mod && mod.exports;
      if (exp && (typeof exp === "object" || typeof exp === "function")) {
        out.push(exp);
      }
    }
    return out;
  }

  function iterWebpackFactoryExports(req, factoryMatcher) {
    const out = [];
    if (!req.m) return out;
    for (const [id, factory] of Object.entries(req.m)) {
      if (req.c && Object.prototype.hasOwnProperty.call(req.c, id)) continue;
      if (typeof factory !== "function") continue;
      let src = "";
      try {
        src = Function.prototype.toString.call(factory);
      } catch (_) {
        continue;
      }
      if (!factoryMatcher(src)) continue;
      try {
        const exp = req(id);
        if (exp && (typeof exp === "object" || typeof exp === "function")) {
          out.push(exp);
        }
      } catch (_) {}
    }
    return out;
  }

  function setModuleProp(obj, key, val) {
    try {
      const desc = Object.getOwnPropertyDescriptor(obj, key);
      if (desc && !desc.writable && !desc.set) {
        if (!desc.configurable) return false;
        Object.defineProperty(obj, key, {
          value: val,
          writable: true,
          enumerable: desc.enumerable !== false,
          configurable: true,
        });
        return true;
      }
      obj[key] = val;
      return obj[key] === val;
    } catch (err) {
      console.error(LOG, "Failed to patch jsx-runtime." + key + ":", err);
      return false;
    }
  }

  function patchJsxRuntime(jsxMod) {
    if (!isJsxRuntimeObject(jsxMod)) return false;
    if (patchedJsxMods.has(jsxMod)) {
      jsxHooked = true;
      return true;
    }

    const origJsx = jsxMod.jsx;
    const origJsxs = jsxMod.jsxs;
    if (origJsx && origJsx.__frameRechargeablesPatched) {
      patchedJsxMods.add(jsxMod);
      jsxHooked = true;
      return true;
    }

    function patchedJsx(type, props, ...rest) {
      return origJsx(maybeWrapType(type), props, ...rest);
    }
    patchedJsx.__frameRechargeablesPatched = true;

    let ok = setModuleProp(jsxMod, "jsx", patchedJsx);
    if (typeof origJsxs === "function") {
      function patchedJsxs(type, props, ...rest) {
        return origJsxs(maybeWrapType(type), props, ...rest);
      }
      patchedJsxs.__frameRechargeablesPatched = true;
      ok = setModuleProp(jsxMod, "jsxs", patchedJsxs) && ok;
    }

    if (ok) {
      patchedJsxMods.add(jsxMod);
      jsxHooked = true;
      console.log(LOG, "Installed jsx-runtime hook (chemistry=" + window.__frameRechargeablesChemistry + ")");
    }
    return ok;
  }

  function tryWebpackHook() {
    const req = captureWebpackRequire();
    if (!req || (!req.c && !req.m)) return false;

    const inspectList = function (list) {
      for (const exp of list) {
        if (!ReactMod && isReactObject(exp)) {
          ReactMod = exp;
        }
        if (isJsxRuntimeObject(exp)) {
          patchJsxRuntime(exp);
        }
      }
    };

    inspectList(iterWebpackCachedExports(req));
    if (!(ReactMod && jsxHooked) && req.m) {
      inspectList(
        iterWebpackFactoryExports(req, function (src) {
          const isReact =
            src.includes(".createElement=") &&
            src.includes(".useState=") &&
            src.includes(".useEffect=");
          const isJsx =
            (src.includes(".jsx=") && src.includes(".jsxs=")) ||
            (src.includes("jsx:") && src.includes("jsxs:"));
          return isReact || isJsx;
        })
      );
    }
    return !!(ReactMod && jsxHooked);
  }

  function findDropdownItemSync() {
    if (DropdownItemComp) return DropdownItemComp;
    const req = captureWebpackRequire();
    if (req && (req.c || req.m)) {
      for (const exp of iterWebpackCachedExports(req)) {
        if (inspectExportsForDropdown(exp)) return DropdownItemComp;
      }
      if (req.m) {
        const candidates = iterWebpackFactoryExports(req, function (src) {
          return (
            src.includes("dropDownControlRef") &&
            src.includes("childrenContainerWidth") &&
            src.includes("bottomSeparator")
          );
        });
        for (const exp of candidates) {
          if (inspectExportsForDropdown(exp)) return DropdownItemComp;
        }
      }
    }
    return DropdownItemComp;
  }

  function collectEsmUrls() {
    /* Prefer already-executed scripts/resources before lazy modulepreload hints. */
    try {
      const scripts = document.querySelectorAll('script[type="module"][src]');
      for (const node of scripts) {
        recordEsmUrl(node.src);
      }
    } catch (_) {}

    try {
      const entries = performance.getEntriesByType("resource");
      for (const entry of entries) {
        recordEsmUrl(entry && entry.name);
      }
    } catch (_) {}

    try {
      const preloads = document.querySelectorAll('link[rel="modulepreload"][href]');
      for (const node of preloads) {
        recordEsmUrl(node.href);
      }
    } catch (_) {}

    return Array.from(knownEsmUrls);
  }

  async function scanEsmModules(wantDropdownOnly) {
    const urls = collectEsmUrls();

    for (const url of urls) {
      if (wantDropdownOnly ? DropdownItemComp : (ReactMod && jsxHooked)) break;
      if (scannedEsmUrls.has(url)) continue;

      let mod;
      try {
        mod = await import(url);
      } catch (_) {
        const fails = (failedEsmCounts.get(url) || 0) + 1;
        failedEsmCounts.set(url, fails);
        if (fails >= 2) {
          scannedEsmUrls.add(url);
        }
        continue;
      }
      if (!mod || typeof mod !== "object") {
        scannedEsmUrls.add(url);
        continue;
      }

      if (!ReactMod && isReactObject(mod)) {
        ReactMod = mod;
      }
      if (!DropdownItemComp) {
        inspectExportsForDropdown(mod);
        if (mod.default) inspectExportsForDropdown(mod.default);
      }

      let keys;
      try {
        keys = Object.keys(mod);
      } catch (_) {
        scannedEsmUrls.add(url);
        continue;
      }
      let finishedKeys = true;
      for (const k of keys) {
        if (wantDropdownOnly ? DropdownItemComp : (ReactMod && jsxHooked)) {
          finishedKeys = false;
          break;
        }
        let exp;
        try {
          exp = mod[k];
        } catch (_) {
          continue;
        }
        if (typeof exp === "function") {
          let src = "";
          try {
            src = Function.prototype.toString.call(exp);
          } catch (_) {
            continue;
          }
          if (src.includes("={exports:{}}).exports,")) {
            let cjs;
            try {
              cjs = exp();
            } catch (_) {
              continue;
            }
            if (!ReactMod && isReactObject(cjs)) {
              ReactMod = cjs;
            }
            if (isJsxRuntimeObject(cjs)) {
              patchJsxRuntime(cjs);
            }
            if (!DropdownItemComp) {
              inspectExportsForDropdown(cjs);
            }
          }
        } else if (exp && typeof exp === "object") {
          if (!ReactMod && isReactObject(exp)) {
            ReactMod = exp;
          }
          if (isJsxRuntimeObject(exp)) {
            patchJsxRuntime(exp);
          }
          if (!DropdownItemComp) {
            inspectExportsForDropdown(exp);
          }
        }
      }
      if (finishedKeys || DropdownItemComp) {
        scannedEsmUrls.add(url);
      }
    }

    return !!(ReactMod && jsxHooked);
  }

  function triggerEsmScan(wantDropdownOnly) {
    if (esmScanPromise) {
      esmScanPending = true;
      if (!wantDropdownOnly) {
        esmScanPendingDropdownOnly = false;
      }
      return esmScanPromise;
    }
    esmScanPromise = scanEsmModules(wantDropdownOnly).finally(function () {
      esmScanPromise = null;
      if (esmScanPending) {
        const nextDropdownOnly = esmScanPendingDropdownOnly;
        esmScanPending = false;
        esmScanPendingDropdownOnly = true;
        if (nextDropdownOnly ? !DropdownItemComp : !(ReactMod && jsxHooked)) {
          triggerEsmScan(nextDropdownOnly);
        }
      }
    });
    return esmScanPromise;
  }

  function setChemistry(next) {
    const clean = next === "alkaline" ? "alkaline" : "nimh";
    window.__frameRechargeablesChemistry = clean;
    for (const fn of window.__frameRechargeablesListeners) {
      try {
        fn(clean);
      } catch (_) {}
    }
    try {
      if (typeof window.__frameRechargeablesSetChemistry === "function") {
        window.__frameRechargeablesSetChemistry(clean);
      } else {
        console.warn(LOG, "Host binding __frameRechargeablesSetChemistry not available");
      }
    } catch (err) {
      console.error(LOG, "Failed to call host binding:", err);
    }
  }

  const CHEMISTRY_OPTIONS = [
    { data: "alkaline", label: "Alkaline (1.5V)" },
    { data: "nimh", label: "Ni-MH (1.2V Rechargeable)" },
  ];

  function getSafeBoundary() {
    if (SafeBoundaryComp || !ReactMod || typeof ReactMod.Component !== "function") {
      return SafeBoundaryComp;
    }
    SafeBoundaryComp = class FrameRechargeablesErrorBoundary extends ReactMod.Component {
      constructor(props) {
        super(props);
        this.state = { failed: false };
      }
      static getDerivedStateFromError() {
        return { failed: true };
      }
      componentDidCatch(err) {
        console.error(LOG, "BatteryChemistryRow render error (isolated):", err);
      }
      render() {
        return this.state.failed ? null : this.props.children;
      }
    };
    return SafeBoundaryComp;
  }

  function BatteryChemistryRow(props) {
    const stateTuple = ReactMod.useState(findDropdownItemSync);
    const DropdownItem = stateTuple[0] || DropdownItemComp;
    const setLocalDropdown = stateTuple[1];

    ReactMod.useEffect(function () {
      if (DropdownItemComp) {
        setLocalDropdown(function () {
          return DropdownItemComp;
        });
        return;
      }
      const onFound = function (fn) {
        setLocalDropdown(function () {
          return fn;
        });
      };
      dropdownWaiters.add(onFound);
      triggerEsmScan(true);
      return function () {
        dropdownWaiters.delete(onFound);
      };
    }, []);

    if (!DropdownItem || !ReactMod) return null;

    return ReactMod.createElement(DropdownItem, {
      label: "Battery Chemistry",
      description: "Calibrate controller battery percentage for disposable alkaline or rechargeable Ni-MH AA cells.",
      layout: "inline",
      bottomSeparator: "standard",
      rgOptions: CHEMISTRY_OPTIONS,
      selectedOption: props.chemistry,
      onChange: function (opt) {
        if (opt && (opt.data === "alkaline" || opt.data === "nimh")) {
          setChemistry(opt.data);
        }
      },
    });
  }

  function makeWrappedFrameBattery(OrigFrameBattery) {
    return function FrameRechargeablesBatteryWrapper(props) {
      /* All hooks run unconditionally every render to preserve Rules of Hooks. */
      const stateTuple = ReactMod.useState(window.__frameRechargeablesChemistry);
      const chemistry = stateTuple[0];
      const setLocalChemistry = stateTuple[1];

      ReactMod.useEffect(function () {
        window.__frameRechargeablesListeners.add(setLocalChemistry);
        setLocalChemistry(window.__frameRechargeablesChemistry);
        return function () {
          window.__frameRechargeablesListeners.delete(setLocalChemistry);
        };
      }, []);

      const origResult = OrigFrameBattery(props);
      if (!origResult) {
        /* Not a Steam Frame controller or neither controller is connected. */
        return origResult;
      }

      const row = ReactMod.createElement(BatteryChemistryRow, { chemistry: chemistry });
      const Boundary = getSafeBoundary();
      const safeRow = Boundary ? ReactMod.createElement(Boundary, null, row) : row;

      return ReactMod.createElement(ReactMod.Fragment, null, origResult, safeRow);
    };
  }

  function maybeWrapType(type) {
    if (typeof type !== "function" || (type.prototype && type.prototype.isReactComponent)) {
      return type;
    }
    const existing = wrappedMap.get(type);
    if (existing) return existing;
    if (checkedFns.has(type)) return type;
    checkedFns.add(type);

    let src = "";
    try {
      src = Function.prototype.toString.call(type);
    } catch (_) {
      return type;
    }
    if (
      src.includes("#Settings_Controller_Battery") &&
      (src.includes("bIsLeftController") || src.includes("IndividualSteamFrameController"))
    ) {
      const wrapped = makeWrappedFrameBattery(type);
      wrappedMap.set(type, wrapped);
      wrappedMap.set(wrapped, wrapped);
      checkedFns.add(wrapped);
      console.log(LOG, "Hooked Steam Frame controller Battery settings component");
      return wrapped;
    }
    return type;
  }

  async function attemptInstall() {
    if (installed) return true;
    if (tryWebpackHook()) {
      installed = true;
      maybeDisconnectPerfObserver();
      return true;
    }
    if (await triggerEsmScan(false)) {
      installed = true;
      maybeDisconnectPerfObserver();
      return true;
    }
    return false;
  }

  let attempts = 0;
  function scheduleInstallAttempt() {
    attemptInstall()
      .then(function (ok) {
        if (ok) return;
        attempts++;
        if (attempts > 120) {
          disconnectPerfObserver();
          window.__frameRechargeablesInstalled = false;
          console.warn(LOG, "Timed out waiting for SteamUI React/jsx-runtime");
          return;
        }
        setTimeout(scheduleInstallAttempt, 500);
      })
      .catch(function (err) {
        console.error(LOG, "Install attempt failed:", err);
        attempts++;
        if (attempts > 120) {
          disconnectPerfObserver();
          window.__frameRechargeablesInstalled = false;
          return;
        }
        setTimeout(scheduleInstallAttempt, 500);
      });
  }
  scheduleInstallAttempt();
})();
