import {
  IconChevronDown,
  IconFolder,
} from "@/components/Icons";
import hero from "@/dsh/conversation/HeroShell.module.css";

type Props = {
  workspace: string;
  onPick: () => void;
};

/** DSH EmptyHero WorkspaceChip — folder + label + chevron. */
export function WorkspaceChip({ workspace, onPick }: Props) {
  const has =
    workspace !== "." && workspace !== "" && workspace.trim().length > 0;
  const label = has
    ? workspace.split(/[/\\]/).filter(Boolean).pop() || workspace
    : undefined;

  return (
    <button
      type="button"
      className={hero.workspace}
      title={has ? workspace : undefined}
      aria-label="Choose workspace"
      onClick={onPick}
    >
      <IconFolder size={16} className={hero.folder} />
      <span className={hero.workspaceLabel}>
        {label ?? "Choose workspace"}
      </span>
      <IconChevronDown size={12} className={hero.chevron} />
    </button>
  );
}
