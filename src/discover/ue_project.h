/* What an Unreal Engine game project uses: its plugins, by the rules of UnrealBuildTool (UEBuildTarget.SetupPlugins),
 * and the third-party modules those plugins and the engine refer to. For the editor target on Win64. Reads descriptors
 * and *.Build.cs, never lists a folder. Paths have forward slashes and are absolute unless said otherwise. */
#ifndef CBM_UE_PROJECT_H
#define CBM_UE_PROJECT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct cbm_ue_project cbm_ue_project_t;

/* NULL if the .uproject cannot be read or is not JSON. */
cbm_ue_project_t *cbm_ue_project_open(const char *uproject);
void cbm_ue_project_free(cbm_ue_project_t *project);
/* The folder of the .uproject. */
const char *cbm_ue_project_dir(const cbm_ue_project_t *project);
/* AdditionalPluginDirectories of the .uproject. */
size_t cbm_ue_project_plugin_dirs(const cbm_ue_project_t *project, const char *const **dirs);

typedef struct {
    const char *root;
    const char *const *dirs; /* every folder below root, relative to it, parents first, each subtree in one piece */
    size_t dir_count;
    const char *const *descriptors; /* *.uplugin, *.Build.cs, *.Target.cs, below root or elsewhere */
    size_t descriptor_count;
    bool third_party; /* also find the unused third-party folders */
    int threads;      /* for reading the descriptors */
} cbm_ue_tree_t;

/* Owned by the project. */
typedef struct {
    const char **plugins; /* names of the enabled plugins, sorted */
    size_t plugin_count;
    const char **unused_plugins; /* folders relative to root */
    size_t unused_plugin_count;
    const char **unused_third_party; /* folders relative to root */
    size_t unused_third_party_count;
    const char *warnings; /* lines for the user, "" if none */
} cbm_ue_usage_t;

/* Once per project. */
bool cbm_ue_project_usage(cbm_ue_project_t *project, const cbm_ue_tree_t *tree, cbm_ue_usage_t *out);

/* ThirdParty, third_party, 3rdparty, vendor ... in any case. */
bool cbm_is_third_party_name(const char *name, size_t len);

#endif
