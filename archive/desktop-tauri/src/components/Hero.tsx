import { HermitMark, type HermitMood } from "@/components/Icons";
import hero from "@/dsh/conversation/HeroShell.module.css";

type Props = {
  mood?: HermitMood;
};

/**
 * DSH EmptyHero parity: headline only (mark 34 + title + preview badge).
 * Workspace chip + composer live on InputBar / ConversationRoot, not here.
 */
export function Hero({ mood = "idle" }: Props) {
  return (
    <div className={hero.root}>
      <div className={hero.stack}>
        <div className={hero.headline}>
          <span className={hero.fishHitbox}>
            <HermitMark size={34} mood={mood} className={`${hero.fish} hermit-hero-mark`} />
          </span>
          <div className={hero.titleGroup}>
            <span>Meet Hermit</span>
            <span className={hero.previewBadge}>Preview</span>
          </div>
        </div>
        <div className={hero.body} />
      </div>
    </div>
  );
}
