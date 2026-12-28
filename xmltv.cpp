#include "xmltv.h"
#include <stdlib.h>
#include <string>
#include <functional>
#include <cstdlib>
#include <libxml/tree.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <zlib.h>


inline static bool startsWith(const char* s1, const char* s2) {
    while (*s2 != '\0') {
        if (*s1 != *s2) {
            return false;
        }

        s1++;
        s2++;
    }

    return true;
}

inline std::string readXmlFile (const std::string& path) {
    std::ostringstream buf;
    std::ifstream input (path.c_str());
    buf << input.rdbuf();
    return buf.str();
}

// Unpacks gzip data in place. The format is detected by the gzip magic bytes,
// not by the file name; data which isn't gzip is left untouched.
// Returns false if the gzip data is corrupt or incomplete.
static bool gunzipIfNeeded(std::string& data) {
    auto isGzip = [](const Bytef* p, size_t len) { return len >= 2 && p[0] == 0x1f && p[1] == 0x8b; };

    if (!isGzip((const Bytef*) data.data(), data.size()))
        return true;

    z_stream stream = {};
    stream.next_in = (Bytef*) data.data();
    stream.avail_in = data.size();

    // '+ 16' => gzip format only
    if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
        return false;

    std::string result;
    std::vector<char> buf(65536);
    int res;

    while (true) {
        stream.next_out = (Bytef*) buf.data();
        stream.avail_out = buf.size();
        res = inflate(&stream, Z_NO_FLUSH);

        if (res != Z_OK && res != Z_STREAM_END)
            break;

        result.append(buf.data(), buf.size() - stream.avail_out);

        if (res == Z_STREAM_END) {
            // a gzip file may consist of several concatenated members
            if (!isGzip(stream.next_in, stream.avail_in))
                break;
            if ((res = inflateReset(&stream)) != Z_OK)
                break;
        }
    }

    inflateEnd(&stream);

    if (res != Z_STREAM_END)
        return false;

    data.swap(result);
    return true;
}

// Builds a number for the programme from the xmltv channel id and the start time.
// XMLTV has no event ids. The result has to be the same at each run, therefore use
// a fixed algorithm (FNV-1a, 64 bit) instead of std::hash.
static uint64_t createEventKey(const std::string& extid, time_t start) {
    const std::string key = extid + "-" + std::to_string(start);
    uint64_t hash = 14695981039346656037ULL;

    for (unsigned char c : key) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }

    return hash;
}

time_t getEpoch(const char* xmltime) {
    struct tm buf = {};
    buf.tm_isdst = -1;

    strptime(xmltime, "%0Y%0m%0d%H%M%S %z", &buf);

    long offset = buf.tm_gmtoff;
    time_t epoch = timegm(&buf);
    epoch -= offset;

    return epoch;
}

xsltStylesheetPtr Xmltv::pxsltStylesheet = NULL;

Xmltv::Xmltv() {
    stmtByFileRef = NULL;
    selectByTag = NULL;
    selectDistBySource = NULL;
    selectId = NULL;
    stmtMarkOldEvents = NULL;
    stmtMarkLegacyEvents = NULL;
}

Xmltv::~Xmltv() {
    delete stmtByFileRef;
    delete selectByTag;
    delete selectDistBySource;
    delete selectId;
    delete stmtMarkOldEvents;
    delete stmtMarkLegacyEvents;

    if (pxsltStylesheet)
        xsltFreeStylesheet(pxsltStylesheet);
}

int Xmltv::init(cEpgd *aObject, int aUtf8) {
    Plugin::init(aObject, aUtf8);

    if (pxsltStylesheet == NULL) {
        pxsltStylesheet = loadXSLT(getSource(), confDir, utf8);
    }

    return done;
}

int Xmltv::initDb() {
    int status = success;

    // --------
    // by fileref (for pictures)
    // select name from fileref
    //     where source = ? and fileref = ?

    stmtByFileRef = new cDbStatement(obj->fileDb);

    stmtByFileRef->build("select ");
    stmtByFileRef->bind("Name", cDBS::bndOut);
    stmtByFileRef->build(" from %s where ", obj->fileDb->TableName());
    stmtByFileRef->bind("Source", cDBS::bndIn | cDBS::bndSet);
    stmtByFileRef->bind("FileRef", cDBS::bndIn | cDBS::bndSet, " and ");

    status += stmtByFileRef->prepare();

    /*
     * by filename
     * select tag from fileref
     * where name = ?;
     */
    selectByTag = new cDbStatement(obj->fileDb);

    selectByTag->build("select ");
    selectByTag->bind("Tag", cDBS::bndOut);
    selectByTag->build(" from %s where ", obj->fileDb->TableName());
    selectByTag->bind("name", cDBS::bndIn | cDBS::bndSet);

    status += selectByTag->prepare();

    // --------
    // select distinct extid from channelmap
    //   where source = ?

    selectDistBySource = new cDbStatement(obj->mapDb);
    selectDistBySource->build("select ");
    selectDistBySource->bind("ExternalId", cDBS::bndOut, "distinct ");
    selectDistBySource->build(" from %s where ", obj->mapDb->TableName());
    selectDistBySource->bind("Source", cDBS::bndIn | cDBS::bndSet);

    status += selectDistBySource->prepare();


    // ---------
    // select channelid, mergesp from channelmap
    //     where source = ? and extid = ?

    selectId = new cDbStatement(obj->mapDb);
    selectId->build("select ");
    selectId->bind("ChannelId", cDBS::bndOut);
    selectId->bind("MergeSp", cDBS::bndOut, ", ");
    selectId->bind("Merge", cDBS::bndOut, ", ");
    selectId->build(" from %s where ", obj->mapDb->TableName());
    selectId->bind("Source", cDBS::bndIn | cDBS::bndSet);
    selectId->bind("ExternalId", cDBS::bndIn | cDBS::bndSet, " and ");

    status += selectId->prepare();

    // ----------
    // update events
    //   set updflg = case when updflg in (...) then 'D' else updflg end,
    //       delflg = 'Y',
    //       updsp = unix_timestamp()
    //   where source = '...'
    //     and (source, fileref) not in (select source,fileref from fileref)

    stmtMarkOldEvents = new cDbStatement(obj->eventsDb);

    stmtMarkOldEvents->build("update %s set ", obj->eventsDb->TableName());
    stmtMarkOldEvents->build("updflg = case when updflg in (%s) then 'D' else updflg end, ",
                             cEventState::getDeletable());
    stmtMarkOldEvents->build("delflg = 'Y', updsp = unix_timestamp()");
    stmtMarkOldEvents->build(" where source = '%s'", getSource());
    stmtMarkOldEvents->build(" and  (source, fileref) not in (select source,fileref from fileref)");

    status += stmtMarkOldEvents->prepare();

    // ----------
    // events of older plugin versions, these used the start time (YYYYMMDDhhmmss) as
    // event id. All ids of epgd are below 2^32
    //
    // update events
    //   set updflg = case when updflg in (...) then 'D' else updflg end,
    //       delflg = 'Y',
    //       updsp = unix_timestamp()
    //   where source = '...'
    //     and eventid > 4294967295 and ifnull(delflg, 'N') != 'Y'

    stmtMarkLegacyEvents = new cDbStatement(obj->eventsDb);

    stmtMarkLegacyEvents->build("update %s set ", obj->eventsDb->TableName());
    stmtMarkLegacyEvents->build("updflg = case when updflg in (%s) then 'D' else updflg end, ",
                                cEventState::getDeletable());
    stmtMarkLegacyEvents->build("delflg = 'Y', updsp = unix_timestamp()");
    stmtMarkLegacyEvents->build(" where source = '%s'", getSource());
    stmtMarkLegacyEvents->build(" and eventid > 4294967295 and ifnull(delflg, 'N') != 'Y'");

    status += stmtMarkLegacyEvents->prepare();

    return status;
}

int Xmltv::ready() {
    static int count = na;

    if (count == na) {
        char *where;

        asprintf(&where, "source = '%s'", getSource());

        if (obj->mapDb->countWhere(where, count) != success)
            count = na;

        free(where);
    }

    return count > 0;
}

int Xmltv::exitDb() {
    delete stmtByFileRef;
    stmtByFileRef = NULL;

    delete selectByTag;
    selectByTag = NULL;

    delete selectDistBySource;
    selectDistBySource = NULL;

    delete selectId;
    selectId = NULL;

    delete stmtMarkOldEvents;
    stmtMarkOldEvents = NULL;

    delete stmtMarkLegacyEvents;
    stmtMarkLegacyEvents = NULL;

    return success;
}

int Xmltv::atConfigItem(const char *Name, const char *Value) {
    if (!strcasecmp(Name, "input")) inputFile = std::string(Value);
    else if (!strcasecmp(Name, "getdata")) getDataScript = std::string(Value);
    else return fail;

    return success;
}

int Xmltv::processDay(int day, int fullupdate, Statistic *stat) {

    if (day != 0) {
        tell(1, "Skipping day %d for XMLTV plugin, since all days ar performed on day 0", day);
        return success;
    }

    // check if script is configured and call it to get epg data
    if (!getDataScript.empty()) {
        int ret = std::system(getDataScript.c_str());
        if (ret != 0) {
            tell(0, "Call of script xmltv.getdata (%s) failed. Aborting...", getDataScript.c_str());
            return fail;
        }
    }

    std::string date = getRelativeDate(day);

    obj->connection->startTransaction();

    // loop over all extid's of channelmap

    obj->mapDb->clear();
    obj->mapDb->setValue("Source", getSource());

    // load xml data only once
    std::string xmlData;
    const bool isUrl = startsWith(inputFile.c_str(), "http://") || startsWith(inputFile.c_str(), "https://");
    if (isUrl) {
        // http url
        int fileSize = 0;
        MemoryStruct data;
        int status = obj->downloadFile(inputFile.c_str(), fileSize, &data);

        // don't rely on data.name, it is only set if the server sends a Content-Disposition header
        if (status != success || data.statusCode != 200 || fileSize <= 0) {
            tell(0, "Download for day (%d) at '%s' failed, aborting, status was %d, http code %ld", day, inputFile.c_str(), status, (long) data.statusCode);
            obj->connection->commit();
            return fail;
        }

        tell(0, "Download for day (%d) at '%s' successful, got %d bytes", day, inputFile.c_str(), fileSize);

        xmlData = std::string(data.memory, fileSize);

        // downloadFile() appends a terminating '\0' which isn't part of the content
        if (xmlData.back() == '\0')
            xmlData.pop_back();
    } else {
        // local file
        xmlData = readXmlFile(inputFile);
    }

    // file or download may be gzip compressed
    if (!gunzipIfNeeded(xmlData)) {
        tell(0, "Error: gzip data of '%s' is corrupt or incomplete, aborting", inputFile.c_str());
        obj->connection->commit();
        return fail;
    }

    if (xmlData.empty()) {
        tell(1, "Input file '%s' is empty or does not exist, nothing to process", inputFile.c_str());
        obj->connection->commit();
        return success;
    }

    size_t xmlDataHash = std::hash<std::string>{}(xmlData);

    std::ostringstream currentHash;
    currentHash << std::hex << xmlDataHash;

    // for urls there is no local file to put the hash beside, use the cache directory
    std::string hashFileName = inputFile + ".hash";
    if (isUrl) {
        std::string cacheDir = std::string(EpgdConfig.cachePath) + "/" + getSource();
        chkDir(cacheDir.c_str());
        hashFileName = cacheDir + "/input.hash";
    }
    std::string storedHash;
    std::ifstream hashIn(hashFileName.c_str());
    std::getline(hashIn, storedHash);
    hashIn.close();

    if (!storedHash.empty() && storedHash == currentHash.str()) {
        tell(1, "Hash of input file '%s' matches stored hash '%s', nothing to process", inputFile.c_str(), storedHash.c_str());
        obj->connection->commit();
        return success;
    }

    bool complete = true;

    for (int res = selectDistBySource->find(); res && !obj->doShutDown(); res = selectDistBySource->fetch()) {
        std::string extid = obj->mapDb->getStrValue("ExternalId");
        std::string filename = extid + "-" + date;

        obj->fileDb->clear();
        obj->fileDb->setValue("name", filename.c_str());
        bool inFileRef = selectByTag->find();

        std::string eTag = obj->fileDb->getStrValue("Tag");

        selectByTag->freeResult();

        // Collect image URI's
        collectImageUris(xmlData);

        std::string fileRef = extid + "-" + date + "-" + eTag;

        if (processXml(xmlData, extid, fileRef.c_str()) != success) {
            stat->rejected++;
            complete = false;
        }
        else {
            obj->fileDb->clear();
            obj->fileDb->setValue("Name", filename.c_str());
            obj->fileDb->setValue("Source", getSource());
            obj->fileDb->setValue("ExternalId", extid.c_str());
            obj->fileDb->setValue("FileRef", fileRef.c_str());
            obj->fileDb->setValue("Tag", eTag.c_str());
            if (inFileRef)
                obj->fileDb->update();
            else
                obj->fileDb->store();

            obj->connection->commit();
            usleep(100000);
            obj->connection->startTransaction();

            obj->fileDb->reset();

            stat->bytes += xmlData.size();
            stat->files++;
        }
    }

    // all programmes are imported with their new ids, remove the ones with the old ids

    if (complete && !obj->doShutDown())
        stmtMarkLegacyEvents->execute();

    obj->connection->commit();

    if (!obj->doShutDown())
       downloadImages();

    // don't store the hash if interrupted, otherwise the rest would be skipped at the next run
    if (!obj->doShutDown()) {
        std::ofstream hashFile(hashFileName.c_str(), std::ios::trunc);
        hashFile << currentHash.str() << std::endl;
        if (!hashFile)
            tell(0, "Error: can't write hash file '%s'", hashFileName.c_str());
    }

    return success;
}

int Xmltv::processXml(const std::string &xmlDoc, const std::string &extid, const std::string &fileRef) {
    xmlDocPtr transformedDoc;
    xmlNodePtr xmlRoot;
    int count = 0;

    xmlDocPtr doc = xmlReadMemory(xmlDoc.c_str(), xmlDoc.length(), "noname.xml", NULL, 0);
    if (doc == NULL) {
        tell(1, "Error: unable to parse XML document");
        return fail;
    }

    // Transform the generated XML
    transformedDoc = xsltApplyStylesheet(pxsltStylesheet, doc, 0);
    xmlFreeDoc(doc);
    if (transformedDoc == NULL) {
        // huh? some error...
        return fail;
    }

    /*
     * Get event-nodes from xml, parse and insert node by node
     */

    if (!(xmlRoot = xmlDocGetRootElement(transformedDoc))) {
        tell(1, "Invalid xml document returned from xslt for '%s', ignoring", fileRef.c_str());
        return fail;
    }

    obj->mapDb->clear();
    obj->mapDb->setValue("ExternalId", extid.c_str());
    obj->mapDb->setValue("Source", getSource());

    for (int f = selectId->find(); f && obj->dbConnected(); f = selectId->fetch()) {
        const char *channelId = obj->mapDb->getStrValue("ChannelId");

        for (xmlNodePtr node = xmlRoot->xmlChildrenNode; node && obj->dbConnected(); node = node->next) {
            int insert;
            char *prop = 0;
            tEventId eventid;

            // skip all unexpected elements

            if (node->type != XML_ELEMENT_NODE || strcmp((char *) node->name, "event") != 0)
                continue;

            // load only desired channels.

            if (!(prop = (char *) xmlGetProp(node, (xmlChar *) "channel")) || !*prop || !(extid == std::string(prop))) {
                continue;
            }

            xmlFree(prop);

            // get start and stop

            char* startProp = (char*) xmlGetProp(node, (xmlChar *) "start");
            char *stopProp = (char*) xmlGetProp(node, (xmlChar *) "stop");

            if (!startProp || !*startProp || !stopProp || !*stopProp) {
                xmlFree(startProp);
                xmlFree(stopProp);
                tell(0, "Missing start or stop time, ignoring!");
                continue;
            }

            time_t startEpoch = getEpoch(startProp);
            time_t stopEpoch = getEpoch(stopProp);

            xmlFree(startProp);
            xmlFree(stopProp);

            // get the event id, epgd takes care that it is unique over all sources

            if (!(eventid = obj->getEventId(getSource(), createEventKey(extid, startEpoch))))
                continue;

            for (xmlNodePtr childs = node->xmlChildrenNode; childs && obj->dbConnected(); childs = childs->next) {
                if (childs->type != XML_ELEMENT_NODE || ((strcmp((char *) childs->name, "starttime") != 0) && (strcmp((char *) childs->name, "duration") != 0)))
                    continue;

                // TODO: Warum müssen hier starttime und duration vertauscht werden?
                //       Was verstehe ich nicht?
                if (strcmp((char *) childs->name, "starttime") != 0) {
                    xmlNodeSetContent(childs, (const xmlChar*)std::to_string(stopEpoch - startEpoch).c_str());
                }

                if (strcmp((char *) childs->name, "duration") != 0) {
                    xmlNodeSetContent(childs, (const xmlChar*)std::to_string(startEpoch).c_str());
                }
            }

            // create event ..

            obj->eventsDb->clear();
            obj->eventsDb->setBigintValue("EventId", eventid);
            obj->eventsDb->setValue("ChannelId", channelId);

            insert = !obj->eventsDb->find();

            obj->eventsDb->setValue("Source", getSource());
            obj->eventsDb->setValue("FileRef", fileRef.c_str());

            // auto parse and set other fields

            obj->parseEvent(obj->eventsDb->getRow(), node);

            // ...

            time_t mergesp = obj->mapDb->getIntValue("MergeSp");
            long starttime = obj->eventsDb->getIntValue("StartTime");
            long merge = obj->mapDb->getIntValue("Merge");

            // store ..

            if (insert) {
                // handle insert

                obj->eventsDb->setValue("Version", 0xFF);
                obj->eventsDb->setValue("TableId", 0L);
                obj->eventsDb->setValue("UseId", 0L);

                if (starttime <= mergesp)
                    obj->eventsDb->setCharValue("UpdFlg", cEventState::usInactive);
                else
                    obj->eventsDb->setCharValue("UpdFlg",
                                                merge > 1 ? cEventState::usMergeSpare : cEventState::usActive);

                obj->eventsDb->insert();
            }
            else {
                if (obj->eventsDb->hasValue("DelFlg", "Y"))
                    obj->eventsDb->setValue("DelFlg", "N");

                if (obj->eventsDb->hasValue("UpdFlg", "D")) {
                    if (starttime <= mergesp)
                        obj->eventsDb->setCharValue("UpdFlg", cEventState::usInactive);
                    else
                        obj->eventsDb->setCharValue("UpdFlg",
                                                    merge > 1 ? cEventState::usMergeSpare : cEventState::usActive);
                }

                obj->eventsDb->update();
            }

            obj->eventsDb->reset();
            count++;
        }
    }

    xmlSaveFileEnc("/tmp/file.xml", transformedDoc, "UTF-8");

    selectId->freeResult();

    xmlFreeDoc(transformedDoc);

    tell(2, "XML File '%s' processed, updated %d events", fileRef.c_str(), count);

    return success;

}

int Xmltv::cleanupAfter() {
    stmtMarkOldEvents->execute();
    return success;
}

// TODO: FIXME
int Xmltv::collectImageUris(const std::string &xmlDoc) {
    // get all Images via Xpath "//image/sizeX [X = 1,2,3,4]"

    if (!EpgdConfig.getepgimages)
        return success;

    // Note: libxml2 global init/cleanup (xmlInitParser/xmlCleanupParser)
    // is handled once by epgd itself - never call it here!
    stringstream xpathExprSS;
    xpathExprSS << "//image[position() <= " << EpgdConfig.maximagesperevent << "]/size" << imageSize;
    std::string xpathExpr = xpathExprSS.str();
    xmlDocPtr doc = xmlReadMemory(xmlDoc.c_str(), xmlDoc.length(), "noname.xml", NULL, 0);
    if (doc == NULL) {
        tell(1, "Error: unable to parse XML document for image collection");
        return fail;
    }

    /* Create xpath evaluation context */
    xmlXPathContextPtr xpathCtx = xmlXPathNewContext(doc);
    if (xpathCtx == NULL) {
        tell(1, "Error: unable to create new XPath context");
        xmlFreeDoc(doc);
        return fail;
    }

    /* Evaluate xpath expression */
    xmlXPathObjectPtr xpathObj = xmlXPathEvalExpression(BAD_CAST xpathExpr.c_str(), xpathCtx);
    xmlChar *image = NULL;

    if (xpathObj) {
        xmlNodeSetPtr nodeset = xpathObj->nodesetval;
        if (nodeset) {
            for (int i = 0; i < nodeset->nodeNr; i++) {
                image = xmlNodeListGetString(doc, nodeset->nodeTab[i]->xmlChildrenNode, 1);
                if (image == NULL)
                    continue;
                // push the URI to the Queue
                if (*image)
                    imagefileSet.insert(std::string((char *) image));
                xmlFree(image);
            }
        }
    }

    /* Cleanup of XPath data */
    xmlXPathFreeObject(xpathObj);
    xmlXPathFreeContext(xpathCtx);

    /* free the document */
    xmlFreeDoc(doc);

    return success;
}

void Xmltv::downloadImages() {
    MemoryStruct data;
    int fileSize = 0;
    std::stringstream path;

    path << EpgdConfig.cachePath << "/" << getSource() << "/";

    tell(0, "Downloading images...");
    int n = 0;
    for (std::set<std::string>::iterator it = imagefileSet.begin(); it != imagefileSet.end() && !obj->doShutDown(); ++it) {
        // check if file is not on disk
        std::size_t found = it->find_last_of("/");
        if (found == std::string::npos) continue;
        std::string filename = it->substr(found + 1);
        std::string fullpath = path.str() + filename;

        if (!fileExists(fullpath.c_str())) {

            data.clear();
            if (obj->downloadFile(it->c_str(), fileSize, &data, 30, userAgent()) != success) {
                tell(1, "Download at '%s' failed", it->c_str());
                continue;
            }
            obj->storeToFs(&data, filename.c_str(), getSource());
            tell(4, "Downloaded '%s' to '%s'", it->c_str(), fullpath.c_str());
            n++;
        }
    }
    imagefileSet.clear();
    tell(0, "Downloaded %d images", n);
}

int Xmltv::getPicture(const char *imagename, const char *fileRef, MemoryStruct *data) {
    data->clear();
    obj->loadFromFs(data, imagename, getSource());
    return data->size;
}

std::string Xmltv::getRelativeDate(int offsetDays) {
    time_t t = time(0);   // get time now
    t += (offsetDays * 60 * 60 * 24);
    struct tm *now = localtime(&t);
    std::stringstream date;
    date << (now->tm_year + 1900) << '-'
    << std::setfill('0') << std::setw(2) << (now->tm_mon + 1)
    << '-' << std::setfill('0') << std::setw(2) << now->tm_mday;
    return date.str();
}

extern "C" void *EPGPluginCreator() { return new Xmltv(); }











