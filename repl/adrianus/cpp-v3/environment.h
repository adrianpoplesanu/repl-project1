#ifndef __ENVIRONMENT_H
#define __ENVIRONMENT_H

#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include "objects.h"
#include "gc.h"

/// Case-insensitive alphabetical order for `__locals()` display (ties: uppercase before lowercase).
bool locals_name_display_order(const std::string& a, const std::string& b);

class GarbageCollector; // forward declaration for GarbageCollector

class Environment {
public:
    mutable std::recursive_mutex mu;
    std::unordered_map<std::string, Ad_Object*> store;
    Environment* outer;
    Environment* bootstrap;
    std::unordered_map<std::string, Environment*> siblings;
    int ref_count;
    bool isBootstrapEnvironment;
    bool isGlobalEnvironment;
    bool isRunningImportCommand;
    bool isInstanceEnvironment;
    Ad_Object* owningInstanceEnvironment;

    Environment();
    ~Environment();
    Ad_Object* Get(const std::string&);
    bool Check(const std::string&);
    void Set(const std::string&, Ad_Object*);
    void setLocalParam(const std::string&, Ad_Object*);
    void addSibling(std::string, Environment*);
    Environment* getSibling(std::string);
    void SetOuterEnvironment(Environment*);
    void SetBootstrapEnvironment(Environment*);
    Ad_Object* lookupOnlyInStore(const std::string&);
    Ad_Object* lookupConstructor();
    void FreeObjectForKey(std::string);
    void PrintStore(int);
    Ad_Object* storeToHashObject(GarbageCollector*);
    Ad_Object* contextToHashObject(GarbageCollector*);
    std::vector<std::string> populateGetattrs();
    Environment* copy(GarbageCollector*);
};

Environment* newEnvironment();
Environment* newEnclosedEnvironment(Environment*);
Environment* newEnclosedEnvironmentUnfreeable(Environment*);

/// Walk `outer` until `isGlobalEnvironment`. Falls back to `env` if none found.
Environment* resolveGlobalEnvironment(Environment* env);

void free_Ad_environment_memory(Environment*);
void Ad_INCREF(Environment*);
void Ad_DECREF(Environment*);

#endif