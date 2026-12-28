PRAGMA foreign_keys=ON;
CREATE TABLE parent (
  id INTEGER PRIMARY KEY
) WITHOUT ROWID;
CREATE TABLE child (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  parent_id INTEGER REFERENCES parent(id),
  status TEXT DEFAULT pending NOT NULL,
  score INTEGER DEFAULT -1 NOT NULL,
  created_at TEXT DEFAULT CURRENT_TIMESTAMP NOT NULL,
  enabled INTEGER DEFAULT TRUE NOT NULL,
  disabled INTEGER DEFAULT FALSE,
  absent INTEGER DEFAULT NULL,
  token TEXT DEFAULT (lower('NEW')),
  CHECK (score >= -1)
);
ALTER TABLE main.child ADD COLUMN "note limit" INTEGER;
ALTER TABLE MaIn.`child` ADD COLUMN note TEXT DEFAULT pending CHECK (length(note) <= score + `note limit`);
ALTER TABLE child RENAME COLUMN note TO memo;
ALTER TABLE child DROP COLUMN memo;
CREATE VIEW active_child AS
SELECT c.id, c.parent_id, p.id AS parent_key
FROM child AS c JOIN parent AS p ON c.parent_id = p.id
WHERE c.status = 'pending';
CREATE TABLE child_copy AS SELECT id FROM child;
