/**
 * Layout constants mirrored from DeepSeek Harness
 * `packages/client/ui-layout/src/client/columns.ts` (official source).
 */
export const CENTER_MIN = 400;
export const SIDEBAR_MIN = 264;
export const SIDEBAR_MAX = 420;
export const SIDEBAR_DEFAULT = 280;
export const SIDEBAR_COLLAPSED = 56;
export const SIDEBAR_DRAWER_BREAKPOINT = 768;
export const SIDEBAR_AUTO_COLLAPSE = 1024;
export const RIGHTBAR_MIN = 300;
export const RIGHTBAR_MAX_RATIO = 0.7;
export const RIGHTBAR_DEFAULT_RATIO = 0.45;

/** Chat content column (ConversationRoot adaptive width). */
export const CHAT_CONTENT_MAX = 880;
/** Composer card ≈ content + 32px. */
export const COMPOSER_CARD_MAX = 912;

export function clampWidth(px: number, min: number, max: number): number {
  return Math.min(max, Math.max(min, Math.round(px)));
}

/**
 * Same shrink order as Harness `computeColumns`: protect center ≥ CENTER_MIN,
 * then size rightbar. Prefer a moderate width so the chat column does not
 * collapse to CENTER_MIN on mid viewports (viewport×0.45 was too greedy).
 */
export function computeRightbarWidth(
  viewport: number,
  sidebar: number,
  rightbarWanted: boolean,
): number {
  if (!rightbarWanted) return 0;
  const available = viewport - sidebar - CENTER_MIN;
  if (available < RIGHTBAR_MIN) return 0;
  /* Prefer ~36% viewport, but never more than ~55% of the free space. */
  const pref = Math.min(viewport * 0.36, available * 0.55);
  return Math.min(
    available,
    clampWidth(pref, RIGHTBAR_MIN, viewport * RIGHTBAR_MAX_RATIO),
  );
}

export function sidebarMode(viewport: number): "wide" | "drawer" | "hidden" {
  if (viewport <= SIDEBAR_DRAWER_BREAKPOINT) return "drawer";
  if (viewport <= SIDEBAR_AUTO_COLLAPSE) return "wide"; /* still show; user may collapse */
  return "wide";
}
