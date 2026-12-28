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
  const SCRIPT_ID = "__SCRIPT_ID__";

  if (!window.__frameRechargeablesListeners) {
    window.__frameRechargeablesListeners = new Set();
  }
  if (!window.__frameRechargeablesUpdateStatusListeners) {
    window.__frameRechargeablesUpdateStatusListeners = new Set();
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
    if (window.__frameRechargeablesScriptId === SCRIPT_ID) {
      window.__frameRechargeablesUpdateFromHost(INITIAL_CHEM);
      return "ready";
    }
    if (typeof window.__frameRechargeablesDispose !== "function") {
      return "legacy";
    }
    try {
      window.__frameRechargeablesDispose();
    } catch (_) {}
  }

  window.__frameRechargeablesChemistry = INITIAL_CHEM === "alkaline" ? "alkaline" : "nimh";
  window.__frameRechargeablesInstalled = true;
  window.__frameRechargeablesScriptId = SCRIPT_ID;

  const LOG = "[frame-rechargeables-ui]";
  const instanceId = Symbol("frame-rechargeables");
  let disposed = false;
  let installRetryTimer = null;
  let notifRetryTimer = null;
  let activeModalMountGuard = null;
  let activeModalToken = null;
  let wpReq = null;
  let ReactMod = null;
  let DropdownItemComp = null;
  let ButtonItemComp = null;
  let ConfirmModalComp = null;
  let ShowModalFn = null;
  let SafeBoundaryComp = null;
  let esmScanPromise = null;
  let esmScanPending = false;
  let esmScanPendingDropdownOnly = true;
  let jsxHooked = false;
  let installed = false;
  let perfObs = null;
  let activeUpdateNotifTag = null;
  let renderedUpdateTag = null;
  let availableUpdate = null;
  let updateOfferToken = null;
  let updateStatus = null;
  const updateControlsListeners = new Set();
  let migrationState = { available: false, prompted: true };
  let migrationAutoPromptTimer = null;
  let migrationAutoPromptDone = false;
  let migrationAutoPromptAttempts = 0;
  const migrationListeners = new Set();

  const patchedJsxMods = new WeakSet();
  const patchedEntries = [];
  const checkedFns = new WeakSet();
  const wrappedMap = new WeakMap();
  const knownEsmUrls = new Set();
  const scannedEsmUrls = new Set();
  const failedEsmCounts = new Map();
  const dropdownWaiters = new Set();

  function dispose() {
    if (disposed) return;
    disposed = true;
    if (installRetryTimer !== null) {
      clearTimeout(installRetryTimer);
      installRetryTimer = null;
    }
    if (notifRetryTimer !== null) {
      clearTimeout(notifRetryTimer);
      notifRetryTimer = null;
    }
    if (migrationAutoPromptTimer !== null) {
      clearTimeout(migrationAutoPromptTimer);
      migrationAutoPromptTimer = null;
    }
    if (activeModalMountGuard !== null) {
      clearTimeout(activeModalMountGuard);
      activeModalMountGuard = null;
    }
    if (
      activeModalToken !== null &&
      window.__frameRechargeablesModalToken === activeModalToken &&
      !window.__frameRechargeablesModalMounted
    ) {
      window.__frameRechargeablesModalOpen = false;
      window.__frameRechargeablesModalToken = null;
    }
    activeModalToken = null;
    if (window.__frameRechargeablesOpenUpdateModal === openUpdateModal) {
      delete window.__frameRechargeablesOpenUpdateModal;
    }
    if (window.__frameRechargeablesOpenMigrationModal === openMigrationModal) {
      delete window.__frameRechargeablesOpenMigrationModal;
    }
    if (window.__frameRechargeablesSetMigration === setMigrationFromHost) {
      delete window.__frameRechargeablesSetMigration;
    }
    disconnectPerfObserver();
    dropdownWaiters.clear();
    updateControlsListeners.clear();
    migrationListeners.clear();
    removeOurUpdateFromTray();
    for (let i = patchedEntries.length - 1; i >= 0; i--) {
      const entry = patchedEntries[i];
      try {
        if (entry.mod[entry.key] === entry.wrapper) {
          setModuleProp(entry.mod, entry.key, entry.original);
        }
      } catch (_) {}
    }
    patchedEntries.length = 0;
    if (window.__frameRechargeablesDispose === dispose) {
      window.__frameRechargeablesInstalled = false;
      delete window.__frameRechargeablesScriptId;
      delete window.__frameRechargeablesDispose;
    }
  }
  window.__frameRechargeablesDispose = dispose;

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
        if (disposed) return;
        let added = false;
        for (const entry of list.getEntries()) {
          if (recordEsmUrl(entry && entry.name)) {
            added = true;
          }
        }
        if (added && dropdownWaiters.size > 0 && !DropdownItemComp) {
          triggerEsmScan(true).catch(function () {});
        }
      });
      perfObs.observe({ type: "resource", buffered: true });
    }
  } catch (_) {}

  function captureWebpackRequire() {
    if (wpReq) return wpReq;
    if (typeof window.__frameRechargeablesWpReq === "function") {
      wpReq = window.__frameRechargeablesWpReq;
      return wpReq;
    }
    const chunk = window.webpackChunksteamui;
    if (!Array.isArray(chunk) || chunk.push === Array.prototype.push) return null;
    try {
      const chunkId = 999987654 + Math.floor(Math.random() * 1000000);
      chunk.push([[chunkId], {}, (req) => { wpReq = req; }]);
      if (typeof wpReq === "function") {
        window.__frameRechargeablesWpReq = wpReq;
      }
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

  function isButtonItemFn(v) {
    if (!v || typeof v !== "object" || typeof v.render !== "function") return false;
    let src = "";
    try {
      src = Function.prototype.toString.call(v.render);
    } catch (_) {
      return false;
    }
    return (
      src.includes("accessibilityNameOrder") &&
      src.includes("fieldClassName") &&
      src.includes("childrenLayout") &&
      src.includes("bottomSeparator")
    );
  }

  function notifyDropdownWaiters() {
    if (!DropdownItemComp) return;
    for (const cb of dropdownWaiters) {
      try {
        cb({ DropdownItem: DropdownItemComp, ButtonItem: ButtonItemComp });
      } catch (_) {}
    }
    if (DropdownItemComp && ButtonItemComp) {
      dropdownWaiters.clear();
    }
    maybeDisconnectPerfObserver();
  }

  function setDropdownItem(fn) {
    if (DropdownItemComp) return;
    DropdownItemComp = fn;
    console.log(LOG, "Found native DropdownItem component");
    notifyDropdownWaiters();
  }

  function setButtonItem(fn) {
    if (ButtonItemComp) return;
    ButtonItemComp = fn;
    console.log(LOG, "Found native ButtonItem component");
    notifyDropdownWaiters();
  }

  function inspectExportsForDropdown(exp) {
    if ((DropdownItemComp && ButtonItemComp) || !exp || typeof exp !== "object") {
      return !!DropdownItemComp;
    }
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
      if (!DropdownItemComp && isDropdownItemFn(v)) {
        setDropdownItem(v);
      } else if (!ButtonItemComp && isButtonItemFn(v)) {
        setButtonItem(v);
      }
      if (DropdownItemComp && ButtonItemComp) return true;
    }
    return !!DropdownItemComp;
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
    if (disposed || !isJsxRuntimeObject(jsxMod)) return false;
    if (patchedJsxMods.has(jsxMod)) {
      jsxHooked = true;
      return true;
    }

    const origJsx = jsxMod.jsx;
    const origJsxs = jsxMod.jsxs;
    const hasJsxs = typeof origJsxs === "function";
    if (
      origJsx &&
      origJsx.__frameRechargeablesInstance === instanceId &&
      (!hasJsxs || origJsxs.__frameRechargeablesInstance === instanceId)
    ) {
      patchedJsxMods.add(jsxMod);
      jsxHooked = true;
      return true;
    }

    function patchedJsx(type, props, key) {
      if (disposed || !ReactMod) {
        if (arguments.length <= 3) return origJsx(type, props, key);
        return origJsx.apply(null, arguments);
      }
      const wrapped = maybeWrapType(type);
      if (arguments.length <= 3) return origJsx(wrapped, props, key);
      const args = Array.prototype.slice.call(arguments);
      args[0] = wrapped;
      return origJsx.apply(null, args);
    }
    patchedJsx.__frameRechargeablesInstance = instanceId;

    const jsxOk = setModuleProp(jsxMod, "jsx", patchedJsx);
    let ok = jsxOk;
    if (hasJsxs) {
      function patchedJsxs(type, props, key) {
        if (disposed || !ReactMod) {
          if (arguments.length <= 3) return origJsxs(type, props, key);
          return origJsxs.apply(null, arguments);
        }
        const wrapped = maybeWrapType(type);
        if (arguments.length <= 3) return origJsxs(wrapped, props, key);
        const args = Array.prototype.slice.call(arguments);
        args[0] = wrapped;
        return origJsxs.apply(null, args);
      }
      patchedJsxs.__frameRechargeablesInstance = instanceId;
      const jsxsOk = setModuleProp(jsxMod, "jsxs", patchedJsxs);
      ok = jsxOk && jsxsOk;
      if (ok) {
        patchedEntries.push({ mod: jsxMod, key: "jsx", wrapper: patchedJsx, original: origJsx });
        patchedEntries.push({ mod: jsxMod, key: "jsxs", wrapper: patchedJsxs, original: origJsxs });
      } else {
        if (jsxOk && jsxMod.jsx === patchedJsx) {
          setModuleProp(jsxMod, "jsx", origJsx);
        }
        if (jsxsOk && jsxMod.jsxs === patchedJsxs) {
          setModuleProp(jsxMod, "jsxs", origJsxs);
        }
      }
    } else if (ok) {
      patchedEntries.push({ mod: jsxMod, key: "jsx", wrapper: patchedJsx, original: origJsx });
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
    if (ReactMod && jsxHooked) {
      disconnectPerfObserver();
      return true;
    }
    return false;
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
    if (disposed) return false;
    const urls = collectEsmUrls();

    for (const url of urls) {
      if (disposed) return false;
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
      if (disposed) return false;
      if (!mod || typeof mod !== "object") {
        scannedEsmUrls.add(url);
        continue;
      }

      try {
        if (!ReactMod && isReactObject(mod)) {
          ReactMod = mod;
        }
        if (!DropdownItemComp) {
          inspectExportsForDropdown(mod);
          if (mod.default) inspectExportsForDropdown(mod.default);
        }
      } catch (_) {}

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
    if (disposed) return Promise.resolve(false);
    if (esmScanPromise) {
      esmScanPending = true;
      if (!wantDropdownOnly) {
        esmScanPendingDropdownOnly = false;
      }
      return esmScanPromise;
    }
    esmScanPromise = scanEsmModules(wantDropdownOnly).finally(function () {
      esmScanPromise = null;
      if (!disposed && esmScanPending) {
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
    const stateTuple = ReactMod.useState(function () {
      findDropdownItemSync();
      return { DropdownItem: DropdownItemComp, ButtonItem: ButtonItemComp };
    });
    const controls = stateTuple[0];
    const DropdownItem = (controls && controls.DropdownItem) || DropdownItemComp;
    const ButtonItem = (controls && controls.ButtonItem) || ButtonItemComp;
    const setControls = stateTuple[1];

    ReactMod.useEffect(function () {
      if (DropdownItemComp && ButtonItemComp) {
        setControls({ DropdownItem: DropdownItemComp, ButtonItem: ButtonItemComp });
        return;
      }
      const onFound = function (next) {
        setControls({
          DropdownItem: (next && next.DropdownItem) || DropdownItemComp,
          ButtonItem: (next && next.ButtonItem) || ButtonItemComp,
        });
      };
      dropdownWaiters.add(onFound);
      triggerEsmScan(true).catch(function () {});
      return function () {
        dropdownWaiters.delete(onFound);
      };
    }, []);

    if (disposed || !DropdownItem || !ReactMod) return null;

    const chemistry = ReactMod.createElement(DropdownItem, {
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
    return ReactMod.createElement(
      ReactMod.Fragment,
      null,
      chemistry,
      ReactMod.createElement(MigrationRow, { DropdownItem: DropdownItem, ButtonItem: ButtonItem }),
      ReactMod.createElement(UpdateControls, { DropdownItem: DropdownItem })
    );
  }

  function MigrationRow({ DropdownItem, ButtonItem }) {
    const stateTuple = ReactMod.useState(function () {
      return migrationState;
    });
    const mig = stateTuple[0];
    const setMig = stateTuple[1];

    ReactMod.useEffect(function () {
      migrationListeners.add(setMig);
      setMig(migrationState);
      return function () {
        migrationListeners.delete(setMig);
      };
    }, []);

    if (disposed || !mig || !mig.available || !ReactMod) return null;

    if (ButtonItem) {
      return ReactMod.createElement(
        ButtonItem,
        {
          label: "Switch to Cornice",
          description:
            "frame-rechargeables moved into Cornice. Open the installer to switch and keep your setting.",
          layout: "inline",
          bottomSeparator: "standard",
          onClick: function (ev) {
            openMigrationModal(ev);
          },
        },
        "Open Installer"
      );
    }

    return ReactMod.createElement(DropdownItem, {
      label: "Switch to Cornice",
      description:
        "frame-rechargeables moved into Cornice. Choose Open Installer to switch and keep your setting.",
      layout: "inline",
      bottomSeparator: "standard",
      rgOptions: [
        { data: "idle", label: "Choose an action" },
        { data: "open", label: "Open Installer" },
      ],
      selectedOption: "idle",
      onChange: function (opt, ev) {
        if (opt && opt.data === "open") {
          openMigrationModal(ev);
        }
      },
    });
  }

  function refreshUpdateControls() {
    for (const listener of updateControlsListeners) {
      listener({ offer: availableUpdate, status: updateStatus });
    }
  }

  function requestOfferedUpdate(info) {
    if (!availableUpdate || availableUpdate.latestTag !== info.latestTag || !updateOfferToken ||
        typeof window.__frameRechargeablesApplyUpdate !== "function") {
      return false;
    }
    window.__frameRechargeablesApplyUpdate(info.latestTag + " " + updateOfferToken);
    return true;
  }

  function UpdateControls({ DropdownItem }) {
    const [model, setModel] = ReactMod.useState(() => ({ offer: availableUpdate, status: updateStatus }));
    const [confirming, setConfirming] = ReactMod.useState(null);
    const [localError, setLocalError] = ReactMod.useState("");
    ReactMod.useEffect(function () {
      updateControlsListeners.add(setModel);
      setModel({ offer: availableUpdate, status: updateStatus });
      return () => updateControlsListeners.delete(setModel);
    }, []);

    const { offer, status } = model;
    const active = status && (status.phase === "updating" || status.phase === "installing");
    const summary = localError || (status && (
      status.phase === "complete" ? "Installed " + status.tag + "." :
      status.phase === "error" ? status.message || "Update failed." :
      status.phase === "installing" ? "Installing " + status.tag + "…" : "Verifying " + status.tag + "…"
    ));
    if (!offer || active) {
      return summary ? ReactMod.createElement("div", { role: "status" }, summary) : null;
    }

    const reviewing = confirming === offer.latestTag;
    const action = reviewing ? { data: "install", label: "Install and restart SteamVR" } :
      { data: "review", label: "Review " + offer.latestTag };
    const current = reviewing ? "Confirm update" : "Choose an action";
    const options = [{ data: "idle", label: current }, action];
    if (reviewing) options.push({ data: "cancel", label: "Cancel" });
    return ReactMod.createElement(DropdownItem, {
      label: "frame-rechargeables Update",
      description: summary || (reviewing
        ? "Install " + offer.latestTag + "? SteamVR will briefly restart."
        : offer.latestTag + (offer.isPrerelease ? " (pre-release)" : "") + " is available."),
      layout: "inline",
      bottomSeparator: "standard",
      rgOptions: options,
      selectedOption: "idle",
      onChange: function (option) {
        setLocalError("");
        if (option && option.data === "review") {
          setConfirming(offer.latestTag);
        } else if (option && option.data === "install") {
          setConfirming(null);
          try {
            if (!requestOfferedUpdate(offer)) setLocalError("This update is no longer available.");
          } catch (error) {
            setLocalError(String(error));
          }
        } else {
          setConfirming(null);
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

  function isConfirmModalFn(v) {
    if (typeof v !== "function") return false;
    let src = "";
    try {
      src = Function.prototype.toString.call(v);
    } catch (_) {
      return false;
    }
    return (
      src.includes("strOKButtonText") &&
      src.includes("strCancelButtonText") &&
      src.includes("bAlertDialog") &&
      src.includes("bProgressDialog")
    );
  }

  function isShowModalFn(v) {
    if (typeof v !== "function") return false;
    let src = "";
    try {
      src = Function.prototype.toString.call(v);
    } catch (_) {
      return false;
    }
    return (
      src.includes("bForcePopOut") &&
      src.includes("bNeverPopOut") &&
      src.includes("Dialog_DefaultWindowTitle")
    );
  }

  function inspectExportsForModalApis(exp) {
    if ((ConfirmModalComp && ShowModalFn) || !exp || typeof exp !== "object") {
      return !!(ConfirmModalComp && ShowModalFn);
    }
    let keys;
    try {
      keys = Object.keys(exp);
    } catch (_) {
      return false;
    }
    for (const k of keys) {
      if (ConfirmModalComp && ShowModalFn) break;
      let v;
      try {
        v = exp[k];
      } catch (_) {
        continue;
      }
      if (!ConfirmModalComp && isConfirmModalFn(v)) {
        ConfirmModalComp = v;
        console.log(LOG, "Found native ConfirmModal component");
      } else if (!ShowModalFn && isShowModalFn(v)) {
        ShowModalFn = v;
        console.log(LOG, "Found native showModal function");
      }
    }
    return !!(ConfirmModalComp && ShowModalFn);
  }

  async function findModalApisAsync() {
    if (disposed) return false;
    if (ConfirmModalComp && ShowModalFn) return true;

    const req = captureWebpackRequire();
    if (req && (req.c || req.m)) {
      for (const exp of iterWebpackCachedExports(req)) {
        if (inspectExportsForModalApis(exp)) return true;
      }
      if (req.m) {
        const candidates = iterWebpackFactoryExports(req, function (src) {
          return (
            (src.includes("strOKButtonText") && src.includes("bProgressDialog")) ||
            (src.includes("bForcePopOut") && src.includes("Dialog_DefaultWindowTitle"))
          );
        });
        for (const exp of candidates) {
          if (inspectExportsForModalApis(exp)) return true;
        }
      }
    }

    const urls = collectEsmUrls();
    urls.sort(function (a, b) {
      const aDlg = a.includes("/dialogs") ? 0 : 1;
      const bDlg = b.includes("/dialogs") ? 0 : 1;
      return aDlg - bDlg;
    });
    for (const url of urls) {
      if (disposed) return false;
      if (ConfirmModalComp && ShowModalFn) return true;
      if ((failedEsmCounts.get(url) || 0) >= 2) continue;
      let mod;
      try {
        mod = await import(url);
      } catch (_) {
        failedEsmCounts.set(url, (failedEsmCounts.get(url) || 0) + 1);
        continue;
      }
      if (disposed) return false;
      if (!mod || typeof mod !== "object") continue;
      try {
        if (inspectExportsForModalApis(mod)) return true;
        if (mod.default && inspectExportsForModalApis(mod.default)) return true;
      } catch (_) {}

      let keys;
      try {
        keys = Object.keys(mod);
      } catch (_) {
        continue;
      }
      for (const k of keys) {
        if (ConfirmModalComp && ShowModalFn) return true;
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
            if (inspectExportsForModalApis(cjs)) return true;
          }
        } else if (exp && typeof exp === "object") {
          if (inspectExportsForModalApis(exp)) return true;
        }
      }
    }
    return !!(ConfirmModalComp && ShowModalFn);
  }

  function getModalOwnerWindow(ev) {
    const store = window.SteamUIStore;
    return (
      (store &&
        store.WindowStore &&
        store.WindowStore.VRGamepadUIMainWindowInstance &&
        store.WindowStore.VRGamepadUIMainWindowInstance.BrowserWindow) ||
      (store && store.ActiveWindowInstance && store.ActiveWindowInstance.BrowserWindow) ||
      (store &&
        store.WindowStore &&
        store.WindowStore.GamepadUIMainWindowInstance &&
        store.WindowStore.GamepadUIMainWindowInstance.BrowserWindow) ||
      (ev &&
        ev.currentTarget &&
        ev.currentTarget.ownerDocument &&
        ev.currentTarget.ownerDocument.defaultView) ||
      window
    );
  }

  function removeOurUpdateFromTray(predicate) {
    try {
      const store = window.NotificationStore;
      if (store && Array.isArray(store.m_rgNotificationTray) && typeof store.RemoveGroupFromTray === "function") {
        const stale = store.m_rgNotificationTray.filter(function (g) {
          const upd = g && g.notifications && g.notifications[0] && g.notifications[0].__frameRechargeablesUpdate;
          return upd && (!predicate || predicate(upd));
        });
        for (const g of stale) {
          const upd = g.notifications[0].__frameRechargeablesUpdate;
          store.RemoveGroupFromTray(g);
          if (upd && activeUpdateNotifTag === upd.latestTag) {
            activeUpdateNotifTag = null;
          }
        }
      }
    } catch (_) {}
  }

  function UpdateConfirmModal(props) {
    const info = props.info;
    const closeModal = props.closeModal;
    const modalToken = props.modalToken;

    const phaseTuple = ReactMod.useState("confirm");
    const phase = phaseTuple[0];
    const setPhase = phaseTuple[1];

    const errTuple = ReactMod.useState("");
    const errorMsg = errTuple[0];
    const setErrorMsg = errTuple[1];

    const updatingRef = ReactMod.useRef(false);

    ReactMod.useEffect(function () {
      const onStatus = function (status, tag, msg) {
        if (tag !== info.latestTag) return;
        if (status === "updating") {
          updatingRef.current = true;
          setPhase("updating");
        } else if (status === "installing" || status === "started") {
          updatingRef.current = true;
          setPhase("installing");
        } else if (status === "complete") {
          updatingRef.current = false;
          removeOurUpdateFromTray();
          if (typeof closeModal === "function") {
            closeModal();
          }
        } else if (status === "error") {
          updatingRef.current = false;
          setErrorMsg(msg || "Update failed.");
          setPhase("error");
        }
      };
      window.__frameRechargeablesUpdateStatusListeners.add(onStatus);
      if (updateStatus && updateStatus.phase !== "error") {
        onStatus(updateStatus.phase, updateStatus.tag, updateStatus.message);
      }
      return function () {
        window.__frameRechargeablesUpdateStatusListeners.delete(onStatus);
      };
    }, [closeModal, info.latestTag]);

    ReactMod.useEffect(function () {
      if (phase !== "updating" && phase !== "installing") return;
      const timer = setTimeout(function () {
        updatingRef.current = false;
        setErrorMsg("Update timed out. Try again or run install.sh from Konsole.");
        setPhase("error");
      }, 780000);
      return function () {
        clearTimeout(timer);
      };
    }, [phase]);

    ReactMod.useEffect(function () {
      if (modalToken) {
        window.__frameRechargeablesModalToken = modalToken;
      }
      window.__frameRechargeablesModalOpen = true;
      window.__frameRechargeablesModalMounted = true;
      return function () {
        if (!modalToken || window.__frameRechargeablesModalToken === modalToken) {
          window.__frameRechargeablesModalMounted = false;
          window.__frameRechargeablesModalOpen = false;
          window.__frameRechargeablesModalToken = null;
        }
      };
    }, [modalToken]);

    if (!ConfirmModalComp) return null;

    if (phase === "updating" || phase === "installing") {
      return ReactMod.createElement(ConfirmModalComp, {
        closeModal: closeModal,
        bProgressDialog: true,
        bDisableBackgroundDismiss: true,
        strTitle: "Updating frame-rechargeables",
        strDescription:
          phase === "installing"
            ? "Installing " + info.latestTag + "... SteamVR will restart shortly."
            : "Downloading and verifying " + info.latestTag + "...",
      });
    }

    if (phase === "error") {
      return ReactMod.createElement(ConfirmModalComp, {
        closeModal: closeModal,
        bAlertDialog: true,
        bDestructiveWarning: true,
        strTitle: "Update Failed",
        strDescription: errorMsg,
        strOKButtonText: "Close",
      });
    }

    const label = info.isPrerelease ? info.latestTag + " (pre-release)" : info.latestTag;
    return ReactMod.createElement(ConfirmModalComp, {
      closeModal: closeModal,
      bCloseAfterOK: false,
      strTitle: "Update frame-rechargeables?",
      strDescription: ReactMod.createElement(
        ReactMod.Fragment,
        null,
        ReactMod.createElement("div", null, "Update from v" + info.currentVersion + " to " + label + "?"),
        ReactMod.createElement("div", { style: { marginTop: "6px" } }, "SteamVR will briefly restart to apply the update.")
      ),
      strOKButtonText: "Update & Restart",
      strCancelButtonText: "Later",
      onOK: function () {
        if (updatingRef.current) return;
        updatingRef.current = true;
        setPhase("updating");
        try {
          if (!requestOfferedUpdate(info)) {
            updatingRef.current = false;
            setErrorMsg("This update is no longer available. Open Battery Chemistry to check again.");
            setPhase("error");
          }
        } catch (err) {
          updatingRef.current = false;
          setErrorMsg(String(err));
          setPhase("error");
        }
      },
    });
  }

  function openUpdateModal(info, ev) {
    if (disposed || window.__frameRechargeablesModalOpen || !ReactMod) return;
    const modalToken = Symbol("frame-rechargeables-modal");
    activeModalToken = modalToken;
    window.__frameRechargeablesModalToken = modalToken;
    window.__frameRechargeablesModalOpen = true;
    window.__frameRechargeablesModalMounted = false;
    const ownerWindow = getModalOwnerWindow(ev);
    const clearModalGuard = function () {
      if (activeModalMountGuard !== null) {
        clearTimeout(activeModalMountGuard);
        activeModalMountGuard = null;
      }
    };
    const resetModalFlagsIfOwner = function () {
      if (activeModalToken === modalToken) {
        activeModalToken = null;
      }
      if (window.__frameRechargeablesModalToken === modalToken) {
        window.__frameRechargeablesModalOpen = false;
        window.__frameRechargeablesModalMounted = false;
        window.__frameRechargeablesModalToken = null;
      }
    };
    findModalApisAsync()
      .then(function (ok) {
        if (disposed || !ok || !ConfirmModalComp || !ShowModalFn) {
          resetModalFlagsIfOwner();
          if (!disposed) {
            console.warn(LOG, "Native ConfirmModal/showModal not found");
          }
          return;
        }
        const modalEl = ReactMod.createElement(UpdateConfirmModal, {
          info: info,
          modalToken: modalToken,
        });
        clearModalGuard();
        activeModalMountGuard = setTimeout(function () {
          activeModalMountGuard = null;
          if (
            !disposed &&
            window.__frameRechargeablesModalToken === modalToken &&
            !window.__frameRechargeablesModalMounted
          ) {
            resetModalFlagsIfOwner();
          }
        }, 2000);
        return Promise.resolve(
          ShowModalFn(modalEl, ownerWindow, {
            strTitle: "Update frame-rechargeables?",
            bNeverPopOut: true,
            fnOnClose: function () {
              clearModalGuard();
              resetModalFlagsIfOwner();
            },
          })
        );
      })
      .catch(function (err) {
        clearModalGuard();
        resetModalFlagsIfOwner();
        console.error(LOG, "Failed to open update modal:", err);
      });
  }
  window.__frameRechargeablesOpenUpdateModal = openUpdateModal;

  function markMigrationPrompted() {
    if (migrationState.prompted) return;
    migrationState = { available: migrationState.available, prompted: true };
    for (const listener of migrationListeners) {
      try {
        listener(migrationState);
      } catch (_) {}
    }
    try {
      if (typeof window.__frameRechargeablesMigrationPrompted === "function") {
        window.__frameRechargeablesMigrationPrompted("1");
      }
    } catch (_) {}
  }

  async function launchCorniceMigration() {
    try {
      const apps = window.SteamClient && window.SteamClient.Apps;
      if (
        apps &&
        typeof apps.ScanForInstalledNonSteamApps === "function" &&
        typeof apps.LaunchNonSteamApp === "function"
      ) {
        const scanned = await apps.ScanForInstalledNonSteamApps(true);
        const list = Array.isArray(scanned) ? scanned : [];
        const match = list.find(function (app) {
          if (!app || typeof app !== "object") return false;
          const cmd = typeof app.strCmdline === "string" ? app.strCmdline : "";
          const exe = typeof app.strExePath === "string" ? app.strExePath : "";
          const name =
            typeof app.strAppName === "string"
              ? app.strAppName
              : typeof app.strName === "string"
                ? app.strName
                : "";
          return (
            cmd.includes("migrate-to-cornice.sh") ||
            exe.includes("migrate-to-cornice.sh") ||
            name === "Install Cornice"
          );
        });
        if (match && typeof match.strCmdline === "string" && match.strCmdline) {
          await apps.LaunchNonSteamApp(match.strCmdline);
          console.log(LOG, "Launched Cornice installer via SteamClient");
          return { ok: true };
        }
        console.warn(LOG, "Install Cornice shortcut not found in installed non-Steam apps");
      }
    } catch (err) {
      console.error(LOG, "SteamClient LaunchNonSteamApp failed:", err);
    }

    if (typeof window.__frameRechargeablesLaunchMigration === "function") {
      try {
        window.__frameRechargeablesLaunchMigration("launch");
        console.log(LOG, "Launched Cornice installer via host fallback");
        return { ok: true };
      } catch (err) {
        console.error(LOG, "Host fallback migration launch failed:", err);
      }
    }

    return {
      ok: false,
      error: "Could not open Konsole automatically. Open Konsole and run: sh ~/upgrade-to-cornice.sh",
    };
  }

  function CorniceMigrationModal(props) {
    const closeModal = props.closeModal;
    const modalToken = props.modalToken;

    const phaseTuple = ReactMod.useState("ready");
    const phase = phaseTuple[0];
    const setPhase = phaseTuple[1];

    const errTuple = ReactMod.useState("");
    const errorMsg = errTuple[0];
    const setErrorMsg = errTuple[1];

    const launchingRef = ReactMod.useRef(false);

    ReactMod.useEffect(function () {
      if (modalToken) {
        window.__frameRechargeablesModalToken = modalToken;
      }
      window.__frameRechargeablesModalOpen = true;
      window.__frameRechargeablesModalMounted = true;
      return function () {
        if (!modalToken || window.__frameRechargeablesModalToken === modalToken) {
          window.__frameRechargeablesModalMounted = false;
          window.__frameRechargeablesModalOpen = false;
          window.__frameRechargeablesModalToken = null;
        }
      };
    }, [modalToken]);

    if (!ConfirmModalComp) return null;

    if (phase === "launching") {
      return ReactMod.createElement(ConfirmModalComp, {
        closeModal: closeModal,
        bProgressDialog: true,
        bDisableBackgroundDismiss: true,
        strTitle: "Opening Cornice Installer",
        strDescription: "Launching Konsole...",
      });
    }

    if (phase === "error") {
      return ReactMod.createElement(ConfirmModalComp, {
        closeModal: closeModal,
        bAlertDialog: true,
        strTitle: "Could Not Open Installer",
        strDescription: errorMsg,
        strOKButtonText: "Close",
      });
    }

    return ReactMod.createElement(ConfirmModalComp, {
      closeModal: closeModal,
      bCloseAfterOK: false,
      strTitle: "Switch to Cornice",
      strDescription: ReactMod.createElement(
        ReactMod.Fragment,
        null,
        ReactMod.createElement(
          "div",
          null,
          "frame-rechargeables is now part of Cornice, a single settings menu for Steam Frame mods."
        ),
        ReactMod.createElement(
          "div",
          { style: { marginTop: "8px" } },
          "Your battery chemistry setting will be kept. Select Open Installer to switch (you may be asked to set or enter your SteamOS password once)."
        )
      ),
      strOKButtonText: "Open Installer",
      strCancelButtonText: "Later",
      onCancel: function () {
        markMigrationPrompted();
      },
      onOK: function () {
        if (launchingRef.current) return;
        markMigrationPrompted();
        launchingRef.current = true;
        setPhase("launching");
        launchCorniceMigration()
          .then(function (res) {
            launchingRef.current = false;
            if (res && res.ok) {
              if (typeof closeModal === "function") {
                closeModal();
              }
            } else {
              setErrorMsg(
                (res && res.error) ||
                  "Could not open Konsole automatically. Open Konsole and run: sh ~/upgrade-to-cornice.sh"
              );
              setPhase("error");
            }
          })
          .catch(function (err) {
            launchingRef.current = false;
            setErrorMsg(String(err));
            setPhase("error");
          });
      },
    });
  }

  function openMigrationModal(ev) {
    if (disposed || window.__frameRechargeablesModalOpen || !ReactMod) return;
    const modalToken = Symbol("frame-rechargeables-migration-modal");
    activeModalToken = modalToken;
    window.__frameRechargeablesModalToken = modalToken;
    window.__frameRechargeablesModalOpen = true;
    window.__frameRechargeablesModalMounted = false;
    const ownerWindow = getModalOwnerWindow(ev);
    const clearModalGuard = function () {
      if (activeModalMountGuard !== null) {
        clearTimeout(activeModalMountGuard);
        activeModalMountGuard = null;
      }
    };
    const resetModalFlagsIfOwner = function () {
      if (activeModalToken === modalToken) {
        activeModalToken = null;
      }
      if (window.__frameRechargeablesModalToken === modalToken) {
        window.__frameRechargeablesModalOpen = false;
        window.__frameRechargeablesModalMounted = false;
        window.__frameRechargeablesModalToken = null;
      }
    };
    findModalApisAsync()
      .then(function (ok) {
        if (disposed || !ok || !ConfirmModalComp || !ShowModalFn) {
          resetModalFlagsIfOwner();
          if (!disposed) {
            console.warn(LOG, "Native ConfirmModal/showModal not found for Cornice migration");
          }
          return;
        }
        const modalEl = ReactMod.createElement(CorniceMigrationModal, {
          modalToken: modalToken,
        });
        clearModalGuard();
        activeModalMountGuard = setTimeout(function () {
          activeModalMountGuard = null;
          if (
            !disposed &&
            window.__frameRechargeablesModalToken === modalToken &&
            !window.__frameRechargeablesModalMounted
          ) {
            resetModalFlagsIfOwner();
          }
        }, 2000);
        return Promise.resolve(
          ShowModalFn(modalEl, ownerWindow, {
            strTitle: "Switch to Cornice",
            bNeverPopOut: true,
            fnOnClose: function () {
              clearModalGuard();
              resetModalFlagsIfOwner();
            },
          })
        );
      })
      .catch(function (err) {
        clearModalGuard();
        resetModalFlagsIfOwner();
        console.error(LOG, "Failed to open Cornice migration modal:", err);
      });
  }
  window.__frameRechargeablesOpenMigrationModal = openMigrationModal;

  function scheduleMigrationAutoPrompt(delayMs) {
    if (disposed || migrationAutoPromptDone || !migrationState.available || migrationState.prompted) {
      return;
    }
    if (migrationAutoPromptTimer !== null) {
      clearTimeout(migrationAutoPromptTimer);
      migrationAutoPromptTimer = null;
    }
    migrationAutoPromptTimer = setTimeout(function () {
      migrationAutoPromptTimer = null;
      if (disposed || migrationAutoPromptDone || !migrationState.available || migrationState.prompted) {
        return;
      }
      const busy =
        !installed ||
        !ReactMod ||
        window.__frameRechargeablesModalOpen ||
        (updateStatus && (updateStatus.phase === "updating" || updateStatus.phase === "installing")) ||
        !(window.SteamUIStore && window.SteamClient && window.SteamClient.Apps);
      if (busy) {
        migrationAutoPromptAttempts++;
        if (migrationAutoPromptAttempts <= 240) {
          scheduleMigrationAutoPrompt(500);
        }
        return;
      }
      migrationAutoPromptDone = true;
      openMigrationModal(null);
    }, delayMs);
  }

  function setMigrationFromHost(available, prompted) {
    if (disposed) return;
    migrationState = { available: !!available, prompted: !!prompted };
    for (const listener of migrationListeners) {
      try {
        listener(migrationState);
      } catch (_) {}
    }
    if (migrationState.available && !migrationState.prompted && !migrationAutoPromptDone) {
      scheduleMigrationAutoPrompt(800);
    }
  }
  window.__frameRechargeablesSetMigration = setMigrationFromHost;

  const NOTIF_ICON_LEFT_CTRL =
    "M104.789 78.6405H129.852C131.696 78.6405 133.203 77.1359 133.203 75.2934C133.203 73.451 131.696 71.9464 129.852 71.9464H104.789C102.945 71.9464 101.439 73.451 101.439 75.2934C101.439 77.1359 102.945 78.6405 104.789 78.6405ZM132.895 140.351C132.895 126.165 144.453 114.619 158.655 114.619C172.856 114.619 184.414 126.165 184.414 140.351C184.414 154.538 172.856 166.084 158.655 166.084C144.453 166.084 132.895 154.538 132.895 140.351ZM140.201 140.351C140.201 150.526 148.459 158.775 158.644 158.775C168.829 158.775 177.088 150.526 177.088 140.351C177.088 130.177 168.829 121.927 158.644 121.927C148.459 121.927 140.201 130.177 140.201 140.351ZM111.101 179.707C111.101 177.947 109.677 176.524 107.915 176.524C106.152 176.524 104.728 177.947 104.728 179.707C104.728 181.468 106.152 182.891 107.915 182.891C109.677 182.891 111.101 181.468 111.101 179.707ZM158.644 152.634C165.427 152.634 170.94 147.127 170.94 140.351C170.94 133.575 165.427 128.068 158.644 128.068C151.861 128.068 146.349 133.575 146.349 140.351C146.349 147.127 151.861 152.634 158.644 152.634ZM158.573 259.402H158.614C158.614 259.402 162.179 256.659 165.745 255.472C169.311 254.284 178.338 251.684 180.223 249.688C182.119 247.693 182.447 245.533 181.955 242.564C181.473 239.596 177.58 230.845 175.797 224.857C175.735 224.662 175.674 224.458 175.612 224.243C167.856 228.48 159.669 231.838 151.164 234.274C148.798 258.921 157.855 259.402 158.573 259.402ZM166.329 260.17C164.28 261.04 162.149 262.493 161.421 263.046C160.673 263.629 159.751 263.967 158.798 264.008H158.573C157.517 264.008 153.849 263.711 150.724 259.812C146.974 255.144 145.549 247.007 146.441 235.522C137.024 237.825 127.27 239.002 117.321 239.002C90.8851 239.002 65.7406 230.66 44.8893 215.225C45.1762 215.798 45.4631 216.361 45.7295 216.924C68.6403 265.288 88.0469 397 141.656 397C161.155 397 187.959 382.752 181.043 336.538C181.043 336.538 173.245 297.458 166.329 260.17ZM98.4879 124.179C99.2462 124.179 99.8712 123.565 99.8712 122.797V108.723C99.8712 107.966 99.2564 107.341 98.4879 107.341H85.8849C80.8335 107.341 76.7349 103.237 76.7349 98.2008V84.0961C76.7349 83.3387 76.1202 82.7143 75.3517 82.7143H58.2198C57.4615 82.7143 56.8365 83.3284 56.8365 84.0961V98.2008C56.8365 103.247 52.7277 107.341 47.6865 107.341H35.0835C34.3253 107.341 33.7003 107.955 33.7003 108.723V122.797C33.7003 123.555 34.315 124.179 35.0835 124.179H47.6865C52.738 124.179 56.8365 128.283 56.8365 133.319V147.424C56.8365 148.182 57.4513 148.806 58.2198 148.806H75.3517C76.1099 148.806 76.7349 148.192 76.7349 147.424V133.319C76.7349 128.273 80.8437 124.179 85.8849 124.179H98.4879ZM117.321 234.396C52.5228 234.396 0 181.928 0 117.198C0 52.468 52.5228 0 117.321 0C182.119 0 234.641 52.4782 234.641 117.198C234.641 159.645 212.058 196.811 178.235 217.385C176.893 218.204 175.53 218.992 174.157 219.739C167.108 223.659 159.607 226.863 151.759 229.258C150.16 229.76 148.552 230.21 146.933 230.63C137.475 233.086 127.547 234.396 117.321 234.396ZM158.644 108.477C141.021 108.477 126.737 122.746 126.737 140.351C126.737 157.957 141.021 172.225 158.644 172.225C176.268 172.225 190.551 157.957 190.551 140.351C190.551 122.746 176.268 108.477 158.644 108.477ZM111.685 51.2806C111.685 54.3922 114.206 56.9102 117.321 56.9102C120.436 56.9102 122.956 54.3922 122.956 51.2806C122.956 48.169 120.436 45.651 117.321 45.651C114.206 45.651 111.685 48.169 111.685 51.2806ZM95.2911 75.2934C95.2911 80.5341 99.5433 84.7819 104.789 84.7819H129.852C135.098 84.7819 139.35 80.5341 139.35 75.2934C139.35 70.0528 135.098 65.805 129.852 65.805H104.789C99.5433 65.805 95.2911 70.0528 95.2911 75.2934ZM85.8849 130.32H98.4879C102.648 130.32 106.019 126.953 106.019 122.797V108.723C106.019 104.567 102.648 101.2 98.4879 101.2H85.8849C84.225 101.2 82.8827 99.859 82.8827 98.2008V84.0961C82.8827 79.9404 79.5117 76.5729 75.3517 76.5729H58.2198C54.0598 76.5729 50.6887 79.9404 50.6887 84.0961V98.2008C50.6887 99.859 49.3464 101.2 47.6865 101.2H35.0835C30.9235 101.2 27.5524 104.567 27.5524 108.723V122.797C27.5524 126.953 30.9235 130.32 35.0835 130.32H47.6865C49.3464 130.32 50.6887 131.661 50.6887 133.319V147.424C50.6887 151.58 54.0598 154.947 58.2198 154.947H75.3517C79.5117 154.947 82.8827 151.58 82.8827 147.424V133.319C82.8827 131.661 84.225 130.32 85.8849 130.32ZM119.206 184.047C119.206 174.743 111.654 167.21 102.351 167.21C93.0471 167.21 86.2435 174.027 85.5468 182.696L94.5841 186.432C95.3525 185.91 96.2747 185.603 97.2686 185.603C97.3608 185.603 97.4428 185.603 97.535 185.603L101.552 179.789C101.552 179.789 101.552 179.738 101.552 179.707C101.552 176.207 104.4 173.351 107.915 173.351C111.429 173.351 114.267 176.197 114.267 179.707C114.267 183.218 111.419 186.064 107.915 186.064C107.863 186.064 107.822 186.064 107.771 186.064L102.043 190.148C102.043 190.219 102.043 190.301 102.043 190.373C102.043 193.003 99.9019 195.143 97.2686 195.143C94.9632 195.143 93.0266 193.495 92.586 191.315L86.1206 188.643C88.1186 195.716 94.6251 200.895 102.341 200.895C111.654 200.895 119.196 193.351 119.196 184.057L119.206 184.047ZM99.5536 191.345C98.99 192.686 97.4531 193.321 96.1005 192.768L94.0308 191.918C94.3996 192.686 95.0349 193.321 95.8751 193.669C97.699 194.426 99.7995 193.566 100.558 191.745C100.927 190.864 100.927 189.892 100.558 189.012C100.189 188.131 99.5023 187.435 98.6211 187.067C97.74 186.698 96.8075 186.719 95.9776 187.026L98.1191 187.906C99.4613 188.469 100.097 190.004 99.5433 191.356L99.5536 191.345ZM107.904 183.945C110.241 183.945 112.136 182.051 112.136 179.718C112.136 177.384 110.241 175.49 107.904 175.49C105.568 175.49 103.673 177.384 103.673 179.718C103.673 182.051 105.578 183.945 107.904 183.945Z";
  const NOTIF_ICON_RIGHT_CTRL =
    "M101.439 75.2934C101.439 73.451 102.945 71.9464 104.789 71.9464H129.852C131.696 71.9464 133.203 73.451 133.203 75.2934C133.203 77.1359 131.696 78.6405 129.852 78.6405H104.789C102.945 78.6405 101.439 77.1359 101.439 75.2934ZM140.99 179.707C140.99 177.947 139.566 176.524 137.803 176.524C136.041 176.524 134.617 177.947 134.617 179.707C134.617 181.468 136.041 182.891 137.803 182.891C139.566 182.891 140.99 181.468 140.99 179.707ZM75.9972 127.966C69.2141 127.966 63.7015 133.473 63.7015 140.249C63.7015 147.025 69.2141 152.532 75.9972 152.532C82.7803 152.532 88.2928 147.025 88.2928 140.249C88.2928 133.473 82.7803 127.966 75.9972 127.966ZM143.305 124.281C148.009 124.281 151.83 120.463 151.83 115.765C151.83 111.067 148.009 107.249 143.305 107.249C138.602 107.249 134.781 111.067 134.781 115.765C134.781 120.463 138.602 124.281 143.305 124.281ZM167.856 99.7567C172.559 99.7567 176.381 95.9388 176.381 91.2406C176.381 86.5424 172.559 82.7245 167.856 82.7245C163.153 82.7245 159.331 86.5424 159.331 91.2406C159.331 95.9388 163.153 99.7567 167.856 99.7567ZM101.746 140.351C101.746 154.538 90.1884 166.084 75.9869 166.084C61.7855 166.084 50.2276 154.538 50.2276 140.351C50.2276 126.165 61.7855 114.619 75.9869 114.619C90.1884 114.619 101.746 126.165 101.746 140.351ZM94.4406 140.249C94.4406 130.075 86.1821 121.825 75.9972 121.825C65.8123 121.825 57.5537 130.075 57.5537 140.249C57.5537 150.423 65.8123 158.673 75.9972 158.673C86.1821 158.673 94.4406 150.423 94.4406 140.249ZM87.7088 230.63C86.0898 230.21 84.4811 229.76 82.8827 229.258C75.034 226.863 67.5336 223.659 60.4842 219.739C59.1111 218.992 57.7484 218.204 56.4062 217.385C22.583 196.811 0 159.645 0 117.198C0 52.4782 52.533 0 117.321 0C182.108 0 234.641 52.4782 234.641 117.198C234.641 181.918 182.119 234.396 117.321 234.396C107.095 234.396 97.1661 233.086 87.7088 230.63ZM149.095 184.047C149.095 174.743 141.543 167.21 132.239 167.21C122.936 167.21 116.132 174.027 115.435 182.696L124.473 186.432C125.241 185.91 126.163 185.603 127.157 185.603C127.249 185.603 127.331 185.603 127.424 185.603L131.44 179.789C131.44 179.789 131.44 179.738 131.44 179.707C131.44 176.207 134.289 173.351 137.803 173.351C141.318 173.351 144.156 176.197 144.156 179.707C144.156 183.218 141.307 186.064 137.803 186.064C137.752 186.064 137.711 186.064 137.66 186.064L131.932 190.148C131.932 190.219 131.932 190.301 131.932 190.373C131.932 193.003 129.79 195.143 127.157 195.143C124.852 195.143 122.915 193.495 122.475 191.315L116.009 188.643C118.007 195.716 124.514 200.895 132.229 200.895C141.543 200.895 149.084 193.351 149.084 184.057L149.095 184.047ZM129.452 191.345C128.889 192.686 127.352 193.321 125.999 192.768L123.93 191.918C124.298 192.686 124.934 193.321 125.774 193.669C127.598 194.426 129.698 193.566 130.457 191.745C130.825 190.864 130.825 189.892 130.457 189.012C130.088 188.131 129.401 187.435 128.52 187.067C127.639 186.698 126.706 186.719 125.876 187.026L128.018 187.906C129.36 188.469 129.995 190.004 129.442 191.356L129.452 191.345ZM137.803 183.945C140.139 183.945 142.035 182.051 142.035 179.718C142.035 177.384 140.139 175.49 137.803 175.49C135.467 175.49 133.571 177.384 133.571 179.718C133.571 182.051 135.477 183.945 137.803 183.945ZM182.528 140.29C182.528 132.193 175.961 125.632 167.856 125.632C159.751 125.632 153.183 132.193 153.183 140.29C153.183 148.386 159.751 154.947 167.856 154.947C175.961 154.947 182.528 148.386 182.528 140.29ZM192.406 101.098C184.301 101.098 177.733 107.659 177.733 115.755C177.733 123.851 184.301 130.412 192.406 130.412C200.511 130.412 207.079 123.851 207.079 115.755C207.079 107.659 200.511 101.098 192.406 101.098ZM153.173 91.2304C153.173 99.3268 159.741 105.888 167.845 105.888C175.95 105.888 182.518 99.3268 182.518 91.2304C182.518 83.134 175.95 76.5729 167.845 76.5729C159.741 76.5729 153.173 83.134 153.173 91.2304ZM143.305 101.098C135.201 101.098 128.633 107.659 128.633 115.755C128.633 123.851 135.201 130.412 143.305 130.412C151.41 130.412 157.978 123.851 157.978 115.755C157.978 107.659 151.41 101.098 143.305 101.098ZM111.685 51.2806C111.685 54.3922 114.206 56.9102 117.321 56.9102C120.436 56.9102 122.956 54.3922 122.956 51.2806C122.956 48.169 120.436 45.651 117.321 45.651C114.206 45.651 111.685 48.169 111.685 51.2806ZM95.291 75.2934C95.291 80.5341 99.5432 84.7819 104.789 84.7819H129.852C135.098 84.7819 139.35 80.5341 139.35 75.2934C139.35 70.0528 135.098 65.805 129.852 65.805H104.789C99.5432 65.805 95.291 70.0528 95.291 75.2934ZM107.894 140.351C107.894 122.746 93.6106 108.477 75.9869 108.477C58.3632 108.477 44.0797 122.746 44.0797 140.351C44.0797 157.957 58.3632 172.225 75.9869 172.225C93.6106 172.225 107.894 157.957 107.894 140.351ZM117.321 239.002C107.382 239.002 97.6272 237.825 88.2108 235.533C89.092 247.017 87.6678 255.144 83.9176 259.812C80.7924 263.711 77.1243 264.008 76.0791 264.008H75.8435C74.8906 263.967 73.9786 263.629 73.2204 263.056C72.4929 262.504 70.3719 261.04 68.3124 260.17C61.3961 297.458 53.5987 336.538 53.5987 336.538C46.6824 382.742 73.4868 397 92.9856 397C146.584 397 166.001 265.288 188.912 216.924C189.178 216.361 189.455 215.798 189.752 215.225C168.901 230.671 143.756 239.002 117.321 239.002ZM192.406 124.281C197.109 124.281 200.931 120.463 200.931 115.765C200.931 111.067 197.109 107.249 192.406 107.249C187.703 107.249 183.881 111.067 183.881 115.765C183.881 120.463 187.703 124.281 192.406 124.281ZM73.7942 257.887C75.1364 258.716 76.0279 259.402 76.0279 259.402H76.0791C76.7964 259.402 85.8541 258.921 83.477 234.274C74.9725 231.838 66.7857 228.48 59.0292 224.243C58.9678 224.458 58.9063 224.662 58.8448 224.857C57.062 230.845 53.1786 239.596 52.6867 242.564C52.2052 245.533 52.5228 247.693 54.4184 249.688C56.3037 251.684 65.3307 254.284 68.8965 255.472C70.6793 256.065 72.4622 257.048 73.7942 257.887ZM167.856 131.764C163.153 131.764 159.331 135.581 159.331 140.28C159.331 144.978 163.153 148.796 167.856 148.796C172.559 148.796 176.381 144.978 176.381 140.28C176.381 135.581 172.559 131.764 167.856 131.764Z";

  function UpdateNotifLogo(props) {
    const isToast = !!(props && props.isToast);
    return ReactMod.createElement(
      "svg",
      {
        xmlns: "http://www.w3.org/2000/svg",
        viewBox: "20 20 472 472",
        fill: "none",
        style: {
          width: "100%",
          height: "100%",
          display: "block",
          boxSizing: "border-box",
          padding: isToast ? "2px 0 2px 4px" : "2px",
        },
      },
      ReactMod.createElement(
        "g",
        { transform: "translate(168, 14.5) scale(4.2)" },
        ReactMod.createElement("path", { d: "M33 24V12L6 12V24H33Z", fill: "#59BF40" }),
        ReactMod.createElement("path", {
          fillRule: "evenodd",
          clipRule: "evenodd",
          d: "M0 6H39V14H42V22H39V30H0V6ZM3 9H36V27H3V9Z",
          fill: "#FFFFFF",
        }),
        ReactMod.createElement("path", {
          d: "M23.591 13.3334L18.3713 18.8147L16.0198 16.355L14.1665 18.2756L18.3713 22.6667L25.4443 15.254L23.591 13.3334Z",
          fill: "#FFFFFF",
        })
      ),
      ReactMod.createElement(
        "g",
        { transform: "translate(61, 166.5) scale(0.77)" },
        ReactMod.createElement("path", { fill: "#FFFFFF", d: NOTIF_ICON_LEFT_CTRL })
      ),
      ReactMod.createElement(
        "g",
        { transform: "translate(270, 166.5) scale(0.77)" },
        ReactMod.createElement("path", { fill: "#FFFFFF", d: NOTIF_ICON_RIGHT_CTRL })
      )
    );
  }

  function UpdateNotifTitleIcon(props) {
    return ReactMod.createElement(
      "svg",
      {
        xmlns: "http://www.w3.org/2000/svg",
        viewBox: "0 0 36 36",
        fill: "none",
        className: props && props.className ? props.className : undefined,
      },
      ReactMod.createElement("path", {
        fillRule: "evenodd",
        clipRule: "evenodd",
        d: "M29 23V27H7V23H2V32H34V23H29Z",
        fill: "currentColor",
      }),
      ReactMod.createElement("path", {
        d: "M20 14.1716L24.5858 9.58578L27.4142 12.4142L18 21.8284L8.58582 12.4142L11.4142 9.58578L16 14.1715V2H20V14.1716Z",
        fill: "currentColor",
      })
    );
  }

  function makeWrappedSystemUpdateNotif(OrigSystemUpdateNotif) {
    return function FrameRechargeablesSystemUpdateWrapper(props) {
      const group = props && props.group;
      const notif = group && group.notifications && group.notifications[0];
      const custom = notif && notif.__frameRechargeablesUpdate;
      if (!custom) {
        return OrigSystemUpdateNotif(props);
      }
      try {
        const origResult = OrigSystemUpdateNotif(props);
        if (!origResult || !ReactMod || typeof ReactMod.cloneElement !== "function") {
          return null;
        }
        const p = origResult.props || {};
        const onActivate = function (ev) {
          const fn = window.__frameRechargeablesOpenUpdateModal;
          if (typeof fn === "function") {
            fn(custom, ev);
          }
        };
        /* Popup toast (ShortTemplate): direct string title and body props */
        if (typeof p.title === "string" && typeof p.body === "string") {
          const toastIconClass = p.icon && p.icon.props && p.icon.props.className;
          const element = ReactMod.cloneElement(origResult, {
            logo: ReactMod.createElement(UpdateNotifLogo, { isToast: true }),
            icon: ReactMod.createElement(UpdateNotifTitleIcon, { className: toastIconClass }),
            title: custom.title,
            body: custom.shortBody,
            onActivate: onActivate,
          });
          return ReactMod.createElement(RenderedUpdateNotification, { element, tag: custom.latestTag });
        }
        /* QAM Notifications tab (StandardTemplate): [Header, Body] children */
        if (Array.isArray(p.children) && p.children.length >= 2) {
          const nextChildren = p.children.slice();
          if (nextChildren[0] && nextChildren[0].props) {
            const hdrIcon = nextChildren[0].props.icon;
            const hdrIconClass = hdrIcon && hdrIcon.props && hdrIcon.props.className;
            nextChildren[0] = ReactMod.cloneElement(nextChildren[0], {
              icon: ReactMod.createElement(UpdateNotifTitleIcon, { className: hdrIconClass }),
              title: custom.title,
            });
          }
          if (nextChildren[1] && nextChildren[1].props) {
            nextChildren[1] = ReactMod.cloneElement(nextChildren[1], {
              children: custom.body,
            });
          }
          const element = ReactMod.cloneElement(origResult, {
            logo: ReactMod.createElement(UpdateNotifLogo, { isToast: false }),
            onActivate: onActivate,
            children: nextChildren,
          });
          return ReactMod.createElement(RenderedUpdateNotification, { element, tag: custom.latestTag });
        }
        console.warn(LOG, "Unexpected SystemUpdate notification element shape; hiding custom toast");
      } catch (err) {
        console.error(LOG, "Failed to customize native update notification:", err);
      }
      return null;
    };
  }

  function RenderedUpdateNotification({ element, tag }) {
    ReactMod.useEffect(function () {
      if (disposed || renderedUpdateTag === tag) return;
      try {
        if (typeof window.__frameRechargeablesNotifDispatched === "function") {
          window.__frameRechargeablesNotifDispatched(tag);
          renderedUpdateTag = tag;
        }
      } catch (_) {}
    }, [tag]);
    return element;
  }

  function resolveSystemUpdateType(store) {
    try {
      const proto = Object.getPrototypeOf(store);
      const fn = proto && proto.TestSystemUpdate;
      if (typeof fn === "function") {
        const src = Function.prototype.toString.call(fn);
        const m = /\.OnNotification\([^,]+,\s*(\d+)\s*,/.exec(src);
        if (m) {
          const n = Number(m[1]);
          if (Number.isInteger(n) && n > 0) return n;
        }
      }
    } catch (_) {}
    return 7;
  }

  function dispatchUpdateNotification(info, retriesLeft) {
    if (notifRetryTimer !== null) {
      clearTimeout(notifRetryTimer);
      notifRetryTimer = null;
    }
    if (disposed) return;
    const store = window.NotificationStore;
    if (!installed || !store || typeof store.ProcessNotification !== "function") {
      if (retriesLeft > 0) {
        notifRetryTimer = setTimeout(function () {
          notifRetryTimer = null;
          dispatchUpdateNotification(info, retriesLeft - 1);
        }, 500);
      } else {
        console.warn(LOG, "NotificationStore unavailable; skipped update toast for", info.latestTag);
      }
      return;
    }

    if (activeUpdateNotifTag === info.latestTag) {
      return;
    }

    try {
      removeOurUpdateFromTray();

      const nextId =
        typeof store.m_nNextTestNotificationID === "number"
          ? store.m_nNextTestNotificationID++
          : Math.floor(Date.now() / 1000);
      const notif = {
        notificationID: nextId,
        rtCreated: Math.floor(Date.now() / 1000),
        eType: resolveSystemUpdateType(store),
        nToastDurationMS: 8000,
        eSource: 1,
        bNewIndicator: true,
        data: {
          type: function () {
            return 1;
          },
        },
        __frameRechargeablesUpdate: info,
      };
      const targetInfo = {
        showToast: true,
        sound: 6,
        playSound: true,
        eFeature: 0,
        bEnableInReducedUI: true,
        toastDurationMS: 8000,
        fnTray: function (n, tray) {
          tray.unshift({ eType: n.eType, notifications: [n] });
        },
      };
      store.ProcessNotification(targetInfo, notif, 0);
      activeUpdateNotifTag = info.latestTag;
      console.log(LOG, "Dispatched native update notification for", info.latestTag);
    } catch (err) {
      console.error(LOG, "Failed to dispatch update notification:", err);
    }
  }

  window.__frameRechargeablesNotifyUpdate = function (latestTag, currentVersion, isPrerelease, token, showToast) {
    if (disposed) return;
    if (typeof latestTag !== "string" || !latestTag) {
      availableUpdate = null;
      updateOfferToken = null;
      if (notifRetryTimer !== null) {
        clearTimeout(notifRetryTimer);
        notifRetryTimer = null;
      }
      removeOurUpdateFromTray();
      refreshUpdateControls();
      return;
    }
    const label = isPrerelease ? latestTag + " (pre-release)" : latestTag;
    const info = {
      latestTag: latestTag,
      currentVersion: typeof currentVersion === "string" ? currentVersion : "",
      isPrerelease: !!isPrerelease,
      title: "frame-rechargeables Update",
      shortBody: label + " is available",
      body: "Version " + label + " is available. Select to update.",
    };
    availableUpdate = info;
    updateOfferToken = token;
    refreshUpdateControls();
    if (showToast) dispatchUpdateNotification(info, 120);
  };

  window.__frameRechargeablesOnUpdateStatus = function (status, tag, message) {
    updateStatus = status ? { phase: status, tag: tag, message: message } : null;
    if (status === "complete") {
      removeOurUpdateFromTray(function (upd) { return upd.latestTag === tag; });
      if (activeUpdateNotifTag === tag) {
        activeUpdateNotifTag = null;
      }
    }
    refreshUpdateControls();
    for (const fn of window.__frameRechargeablesUpdateStatusListeners) {
      try {
        fn(status, tag, message);
      } catch (_) {}
    }
  };

  function maybeWrapType(type) {
    if (!ReactMod || typeof type !== "function" || (type.prototype && type.prototype.isReactComponent)) {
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
    if (
      src.includes("#Notification_SystemUpdateAvailable_Title") &&
      src.includes("#Notification_SystemUpdateRestart_Title")
    ) {
      const wrapped = makeWrappedSystemUpdateNotif(type);
      wrappedMap.set(type, wrapped);
      wrappedMap.set(wrapped, wrapped);
      checkedFns.add(wrapped);
      console.log(LOG, "Hooked native SystemUpdate notification component");
      return wrapped;
    }
    return type;
  }

  async function attemptInstall() {
    if (disposed) return false;
    if (installed) return true;
    if (tryWebpackHook()) {
      installed = true;
      maybeDisconnectPerfObserver();
      return true;
    }
    if (await triggerEsmScan(false)) {
      if (disposed) return false;
      installed = true;
      maybeDisconnectPerfObserver();
      return true;
    }
    return false;
  }

  let attempts = 0;
  function scheduleInstallAttempt() {
    if (disposed) return;
    attemptInstall()
      .then(function (ok) {
        if (disposed || ok) return;
        attempts++;
        if (attempts > 120) {
          dispose();
          console.warn(LOG, "Timed out waiting for SteamUI React/jsx-runtime");
          return;
        }
        installRetryTimer = setTimeout(function () {
          installRetryTimer = null;
          scheduleInstallAttempt();
        }, 500);
      })
      .catch(function (err) {
        if (disposed) return;
        console.error(LOG, "Install attempt failed:", err);
        attempts++;
        if (attempts > 120) {
          dispose();
          return;
        }
        installRetryTimer = setTimeout(function () {
          installRetryTimer = null;
          scheduleInstallAttempt();
        }, 500);
      });
  }
  scheduleInstallAttempt();
  return "ready";
})();
