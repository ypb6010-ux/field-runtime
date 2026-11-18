import { useRef, useState } from "react";

// The ref changes synchronously, before React renders the disabled button.
export function useMutationGate() {
  const active = useRef(false);
  const [busy, setBusy] = useState(false);
  return {
    busy,
    start() {
      if (active.current) return false;
      active.current = true;
      setBusy(true);
      return true;
    },
    finish() {
      active.current = false;
      setBusy(false);
    },
  };
}
