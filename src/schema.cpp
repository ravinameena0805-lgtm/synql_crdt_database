#include "synql/schema.hpp"
#include <stdexcept>
#include <unordered_set>

namespace synql {

std::string Relation::ddl() const {
    std::unordered_map<std::string, ForeignKey> fks;
    for (const auto& fk : foreign_keys) {
        fks[fk.field] = fk;
    }

    std::vector<std::string> cols = {"id INTEGER PRIMARY KEY AUTOINCREMENT"};
    for (const auto& f : fields) {
        auto it = fks.find(f);
        if (it != fks.end()) {
            const auto& fk = it->second;
            cols.push_back("\"" + f + "\" INTEGER NOT NULL REFERENCES \"" + fk.ref +
                           "\"(id) ON DELETE " + fk.on_delete);
        } else {
            cols.push_back("\"" + f + "\" TEXT NOT NULL");
        }
    }
    if (!unique.empty()) {
        std::string u = "UNIQUE(";
        for (size_t i = 0; i < unique.size(); ++i) {
            if (i > 0) u += ",";
            u += "\"" + unique[i] + "\"";
        }
        u += ")";
        cols.push_back(std::move(u));
    }

    std::string sql = "CREATE TABLE IF NOT EXISTS \"" + name + "\" (";
    for (size_t i = 0; i < cols.size(); ++i) {
        if (i > 0) sql += ", ";
        sql += cols[i];
    }
    sql += ")";
    return sql;
}

Schema::Schema(std::vector<Relation> relations) {
    for (auto& r : relations) {
        insertion_order_.push_back(r.name);
        relations_.emplace(r.name, std::move(r));
    }
}

const Relation& Schema::operator[](const std::string& name) const {
    auto it = relations_.find(name);
    if (it == relations_.end()) {
        throw std::out_of_range("Unknown relation: " + name);
    }
    return it->second;
}

bool Schema::contains(const std::string& name) const {
    return relations_.find(name) != relations_.end();
}

std::vector<Relation> Schema::ordered() const {
    std::vector<Relation> out;
    std::unordered_set<std::string> seen;

    auto visit = [&](auto& self, const Relation& r) -> void {
        if (seen.count(r.name)) return;
        seen.insert(r.name);
        for (const auto& fk : r.foreign_keys) {
            self(self, (*this)[fk.ref]);
        }
        out.push_back(r);
    };

    for (const auto& name : insertion_order_) {
        visit(visit, (*this)[name]);
    }
    return out;
}

Schema contest_schema() {
    return Schema({
        Relation{"player", {"name"}, {"name"}, {}},
        Relation{"contest", {"name"}, {"name"}, {}},
        Relation{"game", {"contest"}, {}, {ForeignKey{"contest", "contest", "CASCADE"}}},
        Relation{"enrolled", {"player", "contest"}, {}, {
            ForeignKey{"player", "player", "RESTRICT"},
            ForeignKey{"contest", "contest", "RESTRICT"}
        }}
    });
}

} // namespace synql