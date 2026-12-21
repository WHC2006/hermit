/** Follow-the-tail scrolling for OpenUI's thread and the TraceView table.
 *
 * OpenUI's built-in `useScrollToBottom` only reacts to message content and
 * `isRunning`; the process chain lives in a side store and can grow while the
 * message text is unchanged. This hook watches the real scroll container's
 * geometry (ResizeObserver + MutationObserver) and the trajectory store, keeps
 * the view pinned within 64px of the bottom, and pauses as soon as the user
 * scrolls up (wheel, touch drag, PageUp/ArrowUp/Home).
 */
import { useCallback, useEffect, useRef, useState } from "react";
import { subscribeTrace } from "./trace";

const PIN_THRESHOLD = 64;

export type StickyScroll = {
  pinned: boolean;
  showJump: boolean;
  jumpToBottom: () => void;
  /** Attach to the scroll element itself (used by TraceView). */
  bindScrollEl: (el: HTMLElement | null) => void;
};

function findScrollArea(host: HTMLElement): HTMLElement | null {
  /* Match the real scroller first. A broad `[class*='thread-scroll']` also
   * matches OpenUI's outer `.openui-agent-thread-scroll-container`, whose
   * `overflow: hidden` makes every scroll call a silent no-op. */
  const direct =
    host.querySelector<HTMLElement>(".openui-agent-thread-scroll-area") ??
    host.querySelector<HTMLElement>(
      "[class*='thread-scroll-area'], [class*='ScrollArea']",
    );
  if (direct) return direct;
  const all = host.querySelectorAll<HTMLElement>("*");
  for (const el of all) {
    const cs = getComputedStyle(el);
    if (
      /(auto|scroll)/.test(cs.overflowY) &&
      el.scrollHeight > el.clientHeight + 4
    )
      return el;
  }
  return null;
}

export function useStickyScroll(
  hostRef?: React.RefObject<HTMLElement | null>,
  explicitEl?: HTMLElement | null,
): StickyScroll {
  const pinnedRef = useRef(true);
  const programmaticRef = useRef(false);
  const touchYRef = useRef<number | null>(null);
  const [el, setEl] = useState<HTMLElement | null>(explicitEl ?? null);
  const [pinned, setPinned] = useState(true);
  const [showJump, setShowJump] = useState(false);

  const setPin = useCallback((on: boolean) => {
    pinnedRef.current = on;
    setPinned(on);
    setShowJump(!on);
  }, []);

  const scrollToBottom = useCallback((smooth = false) => {
    if (!el) return;
    programmaticRef.current = true;
    try {
      if (smooth && typeof el.scrollTo === "function") {
        el.scrollTo({ top: el.scrollHeight, behavior: "smooth" });
      } else {
        el.scrollTop = el.scrollHeight;
      }
    } catch {
      el.scrollTop = el.scrollHeight;
    }
    /* Keep the guard through smooth-animation scroll events so they don't
     * flip us out of pinned mode mid-flight. */
    const release = () => {
      programmaticRef.current = false;
    };
    if (smooth) setTimeout(release, 650);
    else requestAnimationFrame(release);
  }, [el]);

  const jumpToBottom = useCallback(() => {
    setPin(true);
    scrollToBottom(true);
  }, [scrollToBottom, setPin]);

  const bindScrollEl = useCallback((node: HTMLElement | null) => {
    setEl(node);
  }, []);

  /* Resolve the inner scroll element of a wrapper host (OpenUI thread). */
  useEffect(() => {
    if (explicitEl) {
      setEl(explicitEl);
      return;
    }
    const host = hostRef?.current;
    if (!host) return;
    let raf = 0;
    let tries = 0;
    const scan = () => {
      const found = findScrollArea(host);
      if (found) {
        setEl(found);
        return;
      }
      if (tries++ < 40) raf = requestAnimationFrame(scan);
    };
    scan();
    const mo = new MutationObserver(() => {
      const found = findScrollArea(host);
      if (found) setEl((prev) => (prev === found ? prev : found));
    });
    mo.observe(host, { childList: true, subtree: true });
    return () => {
      cancelAnimationFrame(raf);
      mo.disconnect();
    };
  }, [explicitEl, hostRef]);

  /* Bind listeners and geometry/content observers to the real element. */
  useEffect(() => {
    if (!el) return;
    const node = el;

    const onScroll = () => {
      if (programmaticRef.current) return;
      const dist = node.scrollHeight - node.scrollTop - node.clientHeight;
      if (dist <= PIN_THRESHOLD) setPin(true);
      else setPin(false);
    };
    const onWheel = (e: WheelEvent) => {
      if (e.deltaY < 0) setPin(false);
      else if (
        e.deltaY > 0 &&
        node.scrollHeight - node.scrollTop - node.clientHeight <= PIN_THRESHOLD
      )
        setPin(true);
    };
    const onTouchStart = (e: TouchEvent) => {
      touchYRef.current = e.touches[0]?.clientY ?? null;
    };
    const onTouchMove = (e: TouchEvent) => {
      const y = e.touches[0]?.clientY;
      if (y == null || touchYRef.current == null) return;
      /* Finger dragging down means content moves down = reading upward. */
      if (y > touchYRef.current + 4) setPin(false);
      touchYRef.current = y;
    };
    const onKey = (e: KeyboardEvent) => {
      if (
        e.key === "PageUp" ||
        e.key === "ArrowUp" ||
        e.key === "Home" ||
        (e.key === " " && e.shiftKey)
      ) {
        setPin(false);
      } else if (e.key === "End") {
        setPin(true);
        scrollToBottom(false);
      }
    };
    node.addEventListener("scroll", onScroll, { passive: true });
    node.addEventListener("wheel", onWheel, { passive: true });
    node.addEventListener("touchstart", onTouchStart, { passive: true });
    node.addEventListener("touchmove", onTouchMove, { passive: true });
    node.addEventListener("keydown", onKey);

    const ro = new ResizeObserver(() => {
      if (pinnedRef.current) scrollToBottom(false);
    });
    ro.observe(node);
    const observeChildren = () => {
      for (const c of Array.from(node.children)) {
        if (c instanceof HTMLElement) ro.observe(c);
      }
    };
    observeChildren();
    const contentMo = new MutationObserver(() => {
      observeChildren();
      if (pinnedRef.current) scrollToBottom(false);
    });
    contentMo.observe(node, {
      childList: true,
      subtree: true,
      characterData: true,
    });

    if (pinnedRef.current) scrollToBottom(false);
    return () => {
      node.removeEventListener("scroll", onScroll);
      node.removeEventListener("wheel", onWheel);
      node.removeEventListener("touchstart", onTouchStart);
      node.removeEventListener("touchmove", onTouchMove);
      node.removeEventListener("keydown", onKey);
      ro.disconnect();
      contentMo.disconnect();
    };
  }, [el, scrollToBottom, setPin]);

  /* Any trajectory change while pinned follows the new tail. */
  useEffect(() => {
    return subscribeTrace(() => {
      if (!pinnedRef.current) return;
      requestAnimationFrame(() => scrollToBottom(false));
    });
  }, [scrollToBottom]);

  return { pinned, showJump, jumpToBottom, bindScrollEl };
}
