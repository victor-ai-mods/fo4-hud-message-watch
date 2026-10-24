# HUD Message Watch

Ловушка для редкого сбоя Fallout 4 (1.10.163): сообщения слева сверху перестают появляться до загрузки сейва.
F4SE-плагин без esp, только для диагностики, ничего в игре не меняет.

Что пишет (`<Мои документы>\My Games\Fallout4\F4SE\HudMessageWatch\`):

- `session_<дата>.log` — по файлу на запуск игры (30 последних): каждое сообщение, отправленное в HUD
  (`MSG '<текст>'`), загрузки сейвов и строка состояния очереди всякий раз, когда она меняется;
- `stuck_<дата>.log` — когда очередь стоит (сообщение ждёт 15 с и ничего не меняется, или одни и те же сообщения
  висят 40 с; время в паузящих меню не считается): последние 3 минуты состояния раз в секунду, последние 200
  сообщений и ещё 20 секунд после срабатывания. Не удаляются.

Строка состояния — три звена очереди:

- `model` — очередь движка (HUDMessagesModel): сколько ждёт, `next` (сигнал «можно следующее»), `vaultBoy`
  (идёт картинка Vault Boy квеста — пока она есть, очередь не двигается), `featured` (Vault Boy найденного
  предмета, то же), `modes`, `throttled`;
- `comp` — компонент HUD (HUDMessages): его копии тех же сигналов и ячейка `slot` с сообщением на передачу во Flash;
- `as` — класс `Messages` в HUDMenu.swf: `arr` (ждут во Flash), `shown`, `add` (CanAddMessage), `shift` — расчёт
  сдвига из `UpdatePositions` (`WRAP` = переполнение uint, старые сообщения бесконечно ползут вниз).

Разбор движка — `..\_research\hud-messages-vanish\NOTES.md`.

## Сборка и установка

    python tools/build.py      # Release-DLL; при запущенной игре — через ..\fo4-ncr-mercs\tools\run_limited.py
    python tools/deploy.py     # в D:\Games\Fallout 4\Data\F4SE\Plugins (игра должна быть закрыта)
    python tools/deploy.py --remove

CommonLibF4 берётся из подмодуля Nearest Quest Tracker (`../fo4-nearest-quest-tracker/f4se_plugin/extern/CommonLibF4`).

Лицензия — The Unlicense.
