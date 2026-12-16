#include "plugin.hpp"

Plugin* pluginInstance;

void init(Plugin* p) {
	pluginInstance = p;
	INFO("Mantra Rack: version %s", p->version.c_str());
	p->addModel(modelMantraRack);
}
