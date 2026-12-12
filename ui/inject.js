/*
 * inject.js - Injects a native "Battery Chemistry" (Alkaline / Ni-MH) dropdown
 * into Steam Frame's Settings -> Controller -> Steam Frame Controllers page.
 *
 * Uses zero hardcoded Webpack module IDs or CSS hashes. Discovers React,
 * react/jsx-runtime, Steam's native DropdownItem, and the Frame controller
 * battery row dynamically at runtime.
 */
(function () {
  "use strict";

  const INITIAL_CHEM = "__INITIAL_CHEMISTRY__";

  if (typeof window.__frameRechargeablesChemistry !== "string") {
    window.__frameRechargeablesChemistry = INITIAL_CHEM === "alkaline" ? "alkaline" : "nimh";
  }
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
  window.__frameRechargeablesInstalled = true;

  const LOG = "[frame-rechargeables-ui]";
  let wpReq = null;
  let ReactMod = null;
  let JsxMod = null;
  let DropdownItemComp = null;
  let SafeBoundaryComp = null;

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

  function iterCandidateExports(req, factoryMatcher) {
    const out = [];
    if (req.c) {
      for (const mod of Object.values(req.c)) {
        const exp = mod && mod.exports;
        if (exp && (typeof exp === "object" || typeof exp === "function")) {
          out.push(exp);
        }
      }
      return out;
    }
    if (!req.m) return out;
    for (const [id, factory] of Object.entries(req.m)) {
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

  function findReactAndJsx() {
    const req = captureWebpackRequire();
    if (!req || (!req.c && !req.m)) return false;

    const candidates = iterCandidateExports(req, function (src) {
      const isReact =
        src.includes(".createElement=") &&
        src.includes(".useState=") &&
        src.includes(".useEffect=");
      const isJsx =
        (src.includes(".jsx=") && src.includes(".jsxs=")) ||
        (src.includes("jsx:") && src.includes("jsxs:"));
      return isReact || isJsx;
    });

    for (const exp of candidates) {
      if (
        !ReactMod &&
        typeof exp.createElement === "function" &&
        typeof exp.useState === "function" &&
        typeof exp.useEffect === "function"
      ) {
        ReactMod = exp;
      }
      if (
        !JsxMod &&
        typeof exp.jsx === "function" &&
        typeof exp.jsxs === "function" &&
        exp.Fragment
      ) {
        JsxMod = exp;
      }
      if (ReactMod && JsxMod) return true;
    }
    return !!(ReactMod && JsxMod);
  }

  function findDropdownItem() {
    if (DropdownItemComp) return DropdownItemComp;
    const req = captureWebpackRequire();
    if (!req || (!req.c && !req.m)) return null;

    const candidates = iterCandidateExports(req, function (src) {
      return (
        src.includes("dropDownControlRef") &&
        src.includes("childrenContainerWidth") &&
        src.includes("bottomSeparator")
      );
    });

    for (const exp of candidates) {
      if (typeof exp !== "object") continue;
      let keys;
      try {
        keys = Object.keys(exp);
      } catch (_) {
        continue;
      }
      for (const k of keys) {
        let v;
        try {
          v = exp[k];
        } catch (_) {
          continue;
        }
        if (typeof v !== "function") continue;
        let src = "";
        try {
          src = Function.prototype.toString.call(v);
        } catch (_) {
          continue;
        }
        if (
          src.includes("dropDownControlRef") &&
          src.includes("childrenContainerWidth") &&
          src.includes("bottomSeparator")
        ) {
          DropdownItemComp = v;
          console.log(LOG, "Found native DropdownItem component");
          return DropdownItemComp;
        }
      }
    }
    return null;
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
    const DropdownItem = findDropdownItem();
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

  function installJsxHook() {
    if (!findReactAndJsx()) return false;

    const origJsx = JsxMod.jsx;
    const origJsxs = JsxMod.jsxs;
    if (!origJsx || origJsx.__frameRechargeablesPatched) return true;

    const checkedFns = new WeakSet();
    const wrappedMap = new WeakMap();

    function maybeWrapType(type) {
      if (typeof type !== "function") return type;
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
        src.includes("IndividualSteamFrameController")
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

    function patchedJsx(type, props, key) {
      return origJsx(maybeWrapType(type), props, key);
    }
    function patchedJsxs(type, props, key) {
      return origJsxs(maybeWrapType(type), props, key);
    }
    patchedJsx.__frameRechargeablesPatched = true;
    patchedJsxs.__frameRechargeablesPatched = true;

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

    if (!setModuleProp(JsxMod, "jsx", patchedJsx) || !setModuleProp(JsxMod, "jsxs", patchedJsxs)) {
      return false;
    }
    console.log(LOG, "Installed jsx-runtime hook (chemistry=" + window.__frameRechargeablesChemistry + ")");
    return true;
  }

  if (!installJsxHook()) {
    let attempts = 0;
    const timer = setInterval(function () {
      attempts++;
      if (installJsxHook() || attempts > 120) {
        clearInterval(timer);
      }
    }, 500);
  }
})();
