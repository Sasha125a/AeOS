/* log_autosave.h */
#ifndef LOG_AUTOSAVE_H
#define LOG_AUTOSAVE_H

/* Запускает автосохранение: выбирает fs2 (иначе fs1, иначе fs0),
   открывает/создаёт LOG.TXT и подписывается на uart-лог.
   Возвращает: 0 — включено, -1 — нет подходящего раздела. */
int log_autosave_start(void);

#endif