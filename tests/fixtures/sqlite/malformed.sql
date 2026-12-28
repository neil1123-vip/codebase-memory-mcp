PRAGMA foreign_keys=ON;
CREATE TABLE before_damage (id INTEGER);
CREATE TABLE broken_default (id INTEGER DEFAULT NOT NULL);
CREATE TABLE after_default (id INTEGER);
ALTER TABLE before_damage ADD COLUMN ;
CREATE TABLE after_alter (id INTEGER);
CREATE TRIGGER broken_header AFTER UPDATE OF ON before_damage
BEGIN SELECT header_body(1); END;
CREATE TABLE after_header (id INTEGER);
CREATE TRIGGER broken_body AFTER INSERT ON before_damage
BEGIN UPDATE before_damage SET id = ; END;
CREATE TABLE after_body (id INTEGER);
CREATE TRIGGER survivor AFTER INSERT ON before_damage
BEGIN INSERT INTO after_body(id) VALUES (survived(NEW.id)); END;
SELECT final_call(id) FROM after_body;
ALTER TABLE after_alter ADD COLUMN note TEXT DEFAULT pending CHECK (missing > 0);
