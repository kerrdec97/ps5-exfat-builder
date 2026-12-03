# FPKG packages through the user's own Sony Publishing Tools. Depends on the
# app-wide settings module and on connect/update's GitHub downloader (the Wine
# a Mac downloads once, WineDownload.h); image sources plug in at run time
# through fw::fpkg::registerSourceStager() (see SourceStager.h).
fw_add_module(fw_engine_fpkg DEPENDS fw_engine_general fw_connect_update)
