import type { ReactNode } from "react";
import idleShell from "@/assets/hermit/idle-shell.svg?raw";
import thinkingShell from "@/assets/hermit/thinking-shell.svg?raw";
import codingShell from "@/assets/hermit/coding-shell.svg?raw";
import successShell from "@/assets/hermit/success-shell.svg?raw";
import errorShell from "@/assets/hermit/error-shell.svg?raw";

type IconProps = {
  size?: number;
  className?: string;
  title?: string;
};

export type HermitMood = "idle" | "thinking" | "coding" | "success" | "error";

const MOOD_SVG: Record<HermitMood, string> = {
  idle: idleShell,
  thinking: thinkingShell,
  coding: codingShell,
  success: successShell,
  error: errorShell,
};

function Svg({
  size = 16,
  className,
  title,
  children,
}: IconProps & { children: ReactNode }) {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 16 16"
      fill="none"
      xmlns="http://www.w3.org/2000/svg"
      className={className}
      aria-hidden={title ? undefined : true}
      role={title ? "img" : undefined}
    >
      {title ? <title>{title}</title> : null}
      {children}
    </svg>
  );
}

/** Designed agent-motion hermit crab (shell + body + eyes). */
export function HermitMark({
  size = 24,
  className,
  mood = "idle",
}: IconProps & { mood?: HermitMood }) {
  const h = Math.round(size * (80 / 96));
  return (
    <span
      className={`hermit-mark${className ? ` ${className}` : ""}`}
      style={{ width: size, height: h, display: "inline-flex" }}
      aria-hidden
      dangerouslySetInnerHTML={{ __html: scaleSvg(MOOD_SVG[mood], size, h) }}
    />
  );
}

function scaleSvg(raw: string, w: number, h: number): string {
  // WebKitGTK + NVIDIA: infinite CSS animations inside injected SVGs freeze the
  // compositor ("没有响应"). Strip <style> so marks stay static glyphs.
  const stripped = raw.replace(/<style[\s\S]*?<\/style>/gi, "");
  return stripped.replace(
    /<svg\b([^>]*)>/,
    (_m, attrs: string) => {
      let next = String(attrs)
        .replace(/\swidth="[^"]*"/g, "")
        .replace(/\sheight="[^"]*"/g, "");
      return `<svg${next} width="${w}" height="${h}">`;
    },
  );
}

export function IconPlus(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M8 3.2v9.6M3.2 8h9.6"
        stroke="currentColor"
        strokeWidth="1.5"
        strokeLinecap="round"
      />
    </Svg>
  );
}

export function IconSearch(p: IconProps) {
  return (
    <Svg {...p}>
      <circle cx="7" cy="7" r="4.2" stroke="currentColor" strokeWidth="1.4" />
      <path
        d="M10.2 10.2L13.2 13.2"
        stroke="currentColor"
        strokeWidth="1.4"
        strokeLinecap="round"
      />
    </Svg>
  );
}

export function IconFolder(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M2.5 5.5h4l1.2 1.5H13.5a1 1 0 011 1v5a1 1 0 01-1 1h-11a1 1 0 01-1-1v-6.5a1 1 0 011-1z"
        stroke="currentColor"
        strokeWidth="1.3"
        strokeLinejoin="round"
      />
    </Svg>
  );
}

export function IconChevronDown(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M4 6.5L8 10.5L12 6.5"
        stroke="currentColor"
        strokeWidth="1.4"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </Svg>
  );
}

export function IconSend(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M8 12.5V3.5M8 3.5L4.5 7M8 3.5L11.5 7"
        stroke="currentColor"
        strokeWidth="1.5"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </Svg>
  );
}

export function IconGear(p: IconProps) {
  return (
    <Svg {...p}>
      <circle cx="8" cy="8" r="2.2" stroke="currentColor" strokeWidth="1.3" />
      <path
        d="M8 2.2v1.4M8 12.4v1.4M2.2 8h1.4M12.4 8h1.4M3.9 3.9l1 1M11.1 11.1l1 1M12.1 3.9l-1 1M4.9 11.1l-1 1"
        stroke="currentColor"
        strokeWidth="1.3"
        strokeLinecap="round"
      />
    </Svg>
  );
}

export function IconPencil(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M10.5 2.8l2.7 2.7L5.8 13H3.1v-2.7L10.5 2.8z"
        stroke="currentColor"
        strokeWidth="1.3"
        strokeLinejoin="round"
      />
    </Svg>
  );
}

export function IconTrash(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M3.5 5h9M6 5V3.5h4V5M5 5l.5 8h5l.5-8"
        stroke="currentColor"
        strokeWidth="1.3"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </Svg>
  );
}

export function IconPin(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M9.8 2.8l3.4 3.4-2.2.6-2.8 2.8-.8 2.8-2.8-.8 2.8-2.8.6-2.2zM6.2 9.8L3.5 12.5"
        stroke="currentColor"
        strokeWidth="1.3"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </Svg>
  );
}

export function IconStop(p: IconProps) {
  return (
    <Svg {...p}>
      <rect
        x="4"
        y="4"
        width="8"
        height="8"
        rx="1.2"
        fill="currentColor"
      />
    </Svg>
  );
}

export function IconSparkle(p: IconProps) {
  return (
    <Svg {...p}>
      <path
        d="M8 2.5l1.1 3.4L12.5 7 9.1 8.1 8 11.5 6.9 8.1 3.5 7l3.4-1.1L8 2.5z"
        stroke="currentColor"
        strokeWidth="1.2"
        strokeLinejoin="round"
      />
    </Svg>
  );
}
