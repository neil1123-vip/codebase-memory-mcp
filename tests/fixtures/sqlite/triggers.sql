CREATE TABLE child (id INTEGER, parent_id INTEGER, status TEXT);
CREATE TABLE audit (child_id INTEGER, action TEXT);
CREATE VIEW child_view AS SELECT id, parent_id, status FROM child;
SELECT before_trigger(0);
CREATE TRIGGER main.touch AFTER UPDATE OF parent_id, status ON child
FOR EACH ROW WHEN NEW.parent_id IS NOT OLD.parent_id
BEGIN
  UPDATE child SET status = lower(NEW.status) WHERE id = NEW.id;
  INSERT INTO audit(child_id, action) VALUES (NEW.id, 'END; CREATE TRIGGER fake');
  DELETE FROM audit WHERE child_id = OLD.id;
  SELECT CASE WHEN NEW.id > 0 THEN changed(NEW.id) ELSE unchanged(OLD.id) END;
END;
CREATE TEMP TRIGGER insert_child INSTEAD OF INSERT ON child_view
BEGIN
  INSERT INTO child(id, parent_id, status)
  VALUES (NEW.id, NEW.parent_id, coalesce(NEW.status, 'new'));
END;
SELECT after_trigger(9);
