/**
 * Layout constants mirrored from DeepSeek Harness
 * `packages/client/ui-layout/src/client/columns.ts` (official source).
 *
 * Hermit keeps the same shrink order (protect center ≥ CENTER_MIN, then
 * size the right rail) but prefers a narrower right column than DSH's
 * viewport×0.45 default — that ratio ate the chat column on mid widths.
 */
export const CENTER_MIN = 400;
export const SIDEBAR_MIN = 264;
export const SIDEBAR_MAX = 420;
export const SIDEBAR_DEFAULT = 280;
export const SIDEBAR_COLLAPSED = 56;
export const SIDEBAR_DRAWER_BREAKPOINT = 768;
export const SIDEBAR_AUTO_COLLAPSE = 1024;
/** DSH floor; Hermit uses a slightly lower usable minimum. */
export const RIGHTBAR_MIN = 260;
/** DSH caps rightbar at 70% viewport; Hermit caps lower so chat stays primary. */
export const RIGHTBAR_MAX_RATIO = 0.38;
/** Official DSH default ratio (viewport); documented, not used raw — see compute. */
export const RIGHTBAR_DEFAULT_RATIO = 0.45;
/** Preferred absolute width for the right rail when space allows. */
export const RIGHTBAR_PREF = 320;

/** Chat content column (ConversationRoot adaptive width). */
export const CHAT_CONTENT_MAX = 880;
/** Composer card ≈ content + 32px. */
export const COMPOSER_CARD_MAX = 912;

export function clampWidth(px: number, min: number, max: number): number {
  return Math.min(max, Math.max(min, Math.round(px)));
}

/**
 * Same shrink order as Harness `computeColumns`: protect center ≥ CENTER_MIN,
 * then size rightbar. Prefer ~RIGHTBAR_PREF / ~28% viewport — not DSH's 45%.
 */
export function computeRightbarWidth(
  viewport: number,
  sidebar: number,
  rightbarWanted: boolean,
): number {
  if (!rightbarWanted) return 0;
  const available = viewport - sidebar - CENTER_MIN;
  if (available < RIGHTBAR_MIN) return 0;
  const pref = Math.min(
    RIGHTBAR_PREF,
    viewport * 0.28,
    available * 0.42,
  );
  const cap = Math.min(available, viewport * RIGHTBAR_MAX_RATIO, 360);
  return Math.min(available, clampWidth(pref, RIGHTBAR_MIN, cap));
}

export function sidebarMode(viewport: number): "wide" | "drawer" | "hidden" {
  if (viewport <= SIDEBAR_DRAWER_BREAKPOINT) return "drawer";
  if (viewport <= SIDEBAR_AUTO_COLLAPSE) return "wide"; /* still show; user may collapse */
  return "wide";
}
