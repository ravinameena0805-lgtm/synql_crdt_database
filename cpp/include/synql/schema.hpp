#pragma once

#include <string>
#include <unordered_map>
#include <vector>

namespace synql {

struct ForeignKey {
    std::string field;
    std::string ref;
    std::string on_delete = "RESTRICT"; // "RESTRICT" (add-win) or "CASCADE" (remove-win)
};

struct Relation {
    std::string name;
    std::vector<std::string> fields;
    std::vector<std::string> unique;
    std::vector<ForeignKey> foreign_keys;

    std::string ddl() const;
};

class Schema {
public:
    Schema() = default;
    explicit Schema(std::vector<Relation> relations);

    const Relation& operator[](const std::string& name) const;
    bool contains(const std::string& name) const;
    std::vector<Relation> ordered() const;

private:
    std::unordered_map<std::string, Relation> relations_;
    std::vector<std::string> insertion_order_;
};

Schema contest_schema();

} // namespace synql