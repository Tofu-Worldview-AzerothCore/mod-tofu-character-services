-- tofu_character_services_2026_12_29_00_talent_builds.sql (mod-tofu-character-services module SQL)
-- What: talent sets without a limit, and the name of a build taken from another character. set_id goes from TINYINT (255) to INT in the five tables of tofu_character_services_2026_12_17_00_talent_sets.sql; no row changes. tofu_talent_equipped holds, for each spec that was last loaded from another character's build, the build's name and the talents it gave ("<talent>:<0-based rank>,..."); the name shows as equipped while the talents are still the same.
-- Schema: acore_characters. Applied by the worldserver's updater as a module file (state MODULE), after the file above. Re-runnable. No stock rows or tables change.
-- Check: SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = 'acore_characters' AND table_name LIKE 'tofu_talent_set%' AND column_name = 'set_id' AND data_type = 'int';  -- expected 5
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofu_talent_equipped';  -- expected 1 row
-- Revert: sql-revert/db-characters/revert_tofu_character_services_2026_12_29_00_talent_builds.sql

ALTER TABLE `tofu_talent_set` MODIFY `set_id` INT UNSIGNED NOT NULL;
ALTER TABLE `tofu_talent_set_talent` MODIFY `set_id` INT UNSIGNED NOT NULL;
ALTER TABLE `tofu_talent_set_action` MODIFY `set_id` INT UNSIGNED NOT NULL;
ALTER TABLE `tofu_talent_set_pet_talent` MODIFY `set_id` INT UNSIGNED NOT NULL;
ALTER TABLE `tofu_talent_set_pet_bar` MODIFY `set_id` INT UNSIGNED NOT NULL;

CREATE TABLE IF NOT EXISTS `tofu_talent_equipped` (
    `guid` INT UNSIGNED NOT NULL,
    `spec` TINYINT UNSIGNED NOT NULL,
    `name` VARCHAR(40) NOT NULL,
    `talents` VARCHAR(1024) NOT NULL,
    PRIMARY KEY (`guid`, `spec`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofu-character-services: the build of another character each spec was last loaded from';
