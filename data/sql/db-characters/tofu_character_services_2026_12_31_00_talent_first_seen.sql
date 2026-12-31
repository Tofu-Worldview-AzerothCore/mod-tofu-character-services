-- tofu_character_services_2026_12_31_00_talent_first_seen.sql (mod-tofu-character-services module SQL)
-- What: tofu_talent_seen holds, for each spec of a level 80 character, the talents it was last seen with ("<talent>:<0-based rank>,...") and when they were first seen. The server's list of talent builds shows equal builds once, under the name of the first. Filled by the module, at a logout and when the list is opened.
-- Schema: acore_characters. Applied by the worldserver's updater as a module file (state MODULE). Re-runnable. No stock rows or tables change.
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofu_talent_seen';  -- expected 1 row
-- Revert: sql-revert/db-characters/revert_tofu_character_services_2026_12_31_00_talent_first_seen.sql

CREATE TABLE IF NOT EXISTS `tofu_talent_seen` (
    `guid` INT UNSIGNED NOT NULL,
    `spec` TINYINT UNSIGNED NOT NULL,
    `since` INT UNSIGNED NOT NULL,
    `talents` VARCHAR(1024) NOT NULL,
    PRIMARY KEY (`guid`, `spec`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofu-character-services: since when each spec of a level 80 has its talents';
