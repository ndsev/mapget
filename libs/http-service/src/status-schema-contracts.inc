R"STATUS(
/** Present declarations separately from the physical type tree. All detail work is
 * triggered by opening a disclosure, against the explorer's authorized artifact. */
class SchemaDeclarations {
    constructor(ui) { this.ui = ui; }

    el(tag, text = "", cls = "") { return this.ui.element(tag, text, cls); }
    note(text) { return this.el("p", text, "schema-message"); }
    button(label, action) {
        const button = this.el("button", label, "button");
        button.type = "button";
        button.addEventListener("click", action);
        return button;
    }

    /** Do not retain a failed promise, append stale data or dereference a removed owner. */
    lazy(title, load, cls = "") {
        const box = this.el("details", "", cls);
        const summary = this.el("summary", title);
        const body = this.el("div", "", "schema-sheet");
        box.append(summary, body);
        let loaded = false;
        const open = async () => {
            if (!box.open || loaded) return;
            loaded = true;
            body.replaceChildren(this.note("Loading declaration..."));
            try {
                const content = await load();
                if (box.isConnected) body.replaceChildren(content);
            } catch (error) {
                if (box.isConnected) {
                    body.replaceChildren(this.note(String(error)), this.button("Retry", open));
                    loaded = false;
                }
            }
        };
        box.addEventListener("toggle", open);
        return box;
    }

    /** An offset belongs to its immutable filtered inventory. Page one never expands descendants. */
    async list(params, render, empty, first = null) {
        const box = this.el("div", "", "schema-list");
        const add = data => {
            for (const row of data.items) box.appendChild(render(row));
            const next = data.nextOffset != null ? {offset: data.nextOffset} :
                data.nextAfter != null ? {after: data.nextAfter} : null;
            if (next) {
                const more = this.button("Show more", async () => {
                    more.disabled = true;
                    try {
                        const page = await this.ui.request({...params, ...next});
                        if (box.isConnected) { more.remove(); add(page); }
                    } catch (error) {
                        more.disabled = false;
                        more.textContent = `Retry next page (${error})`;
                    }
                });
                box.appendChild(more);
            } else if (!box.childElementCount) box.appendChild(this.note(empty));
        };
        add(first ?? await this.ui.request(params));
        return box;
    }

    path(parts, empty = "record itself") {
        const code = this.el("code");
        if (!parts?.length) code.textContent = empty;
        else parts.forEach((p, i) => {
            if (i) code.appendChild(this.el("wbr"));
            code.append(/^[A-Za-z_$][\w$]*$/.test(p) ? (i ? "." : "") + p : "[" + JSON.stringify(p) + "]");
        });
        return code;
    }

    group(title, content) {
        const group = this.el("section", "", "schema-contract-group");
        group.append(this.el("h5", title), content);
        return group;
    }

    seriesList(params, first) {
        return this.list(params, row => this.seriesCard(params.layerId, row),
            "No point-series declarations match this selection.", first);
    }

    seriesCard(layerId, row) {
        const box = this.lazy("", async () => {
            const data = await this.ui.request({view: "pointMeasurements", layerId, series: row.index});
            return this.seriesDetail(layerId, data);
        }, "schema-series");
        const head = box.querySelector("summary");
        const owner = this.el("span", "", "schema-series-owner");
        owner.append(this.el("small", row.attributeLayer), this.el("strong", row.attribute));
        const values = this.el("span", row.outputs.join(", "), "schema-series-outputs");
        head.append(owner, values, this.el("span", row.geometryName ?? `Unique ${row.geometryType}`, "schema-chip"));
        return box;
    }

    measurementPanel(root) {
        const panel = this.el("section", "", "schema-measurements");
        panel.setAttribute("aria-label", "Point measurements");
        const heading = this.el("div", "", "schema-contract-heading");
        heading.append(this.el("span", "USE-SITE CONTRACT", "schema-kicker"), this.el("h4", "Point measurements"));
        panel.appendChild(heading);
        const layer = {view: "pointMeasurements", layerId: root.layerId};
        const focus = root.produced ? {...layer, featureType: root.name} : layer;
        const count = root.pointSeriesCount ?? 0;
        if (count) {
            panel.appendChild(this.lazy(`Browse ${count} point series · ${root.name}`,
                () => this.seriesList(focus), "schema-declaration-link"));
        } else {
            panel.appendChild(this.note(`No point series declared for ${root.name === "Root" ? root.layerId : root.name}. A raw attribute name alone does not declare a measurement.`));
        }
        if (root.produced && root.layerSeriesCount > count)
            panel.appendChild(this.lazy(`All ${root.layerSeriesCount} series in layer ${root.layerId}`,
                () => this.seriesList(layer), "schema-declaration-link"));
        if (root.layerCodecCount)
            panel.appendChild(this.lazy(`Layer codecs (${root.layerCodecCount})`, () => {
                const params = {view: "codecs", layerId: root.layerId};
                return this.list(params, c => this.codec(root.layerId, c.name, c.codeCount), "No named codecs.");
            }, "schema-declaration-link"));
        return panel;
    }

    seriesDetail(layerId, s) {
        const body = this.el("div");
        const geometry = s.geometryName ? `${s.geometryName} (${s.geometryType})` : `By kind: ${s.geometryType} (unique match or explicit attachment binding)`;
        body.append(this.note(`${layerId} / ${s.featureType} / ${s.attributeLayer} / ${s.attribute}`));
        const p = s.position;
        const axes = {dense: "One record per original vertex", vertexIndex: "Original vertex index",
            logicalIndex: "Logical index (vertices and inserted attribute points)", fraction: "Fraction of path length",
            distance: "Distance along path", interval: "Covering interval", vertexMeasure: "Producer vertex measures",
            taggedValidity: "Stored, tagged point validities in record order"};
        const measure = name => ({wgs84Planar2D: "Planar WGS84 (2D)", geographicMetres: "Geographic distance (metres)"}[name] || name);
        const raw = {layout: s.parallel ? "Parallel columns, paired by ordinal" : "Ordered records",
            records: this.path(s.records, "Attribute itself")};
        if (s.branches?.length) Object.assign(raw, {branches: this.path(s.branches), branchTarget: this.path(s.branchTarget),
            branchRecords: this.path(s.branchRecords), hostTarget: this.path(s.hostTarget)});
        if (s.alternative?.length) raw.recordAlternative = this.path(s.alternative);
        if (s.occurrenceContinuations) raw.continuations = "Source may identify a continuation per attachment and record";
        const pos = {geometry, position: axes[p.kind] || p.kind, measure: measure(s.measure),
            sampling: s.sampling === "linear" ? "Linear between decoded anchors; no extrapolation" : "Exact"};
        if (p.kind !== "dense" && p.kind !== "taggedValidity") pos.positionPath = this.path(p.field);
        if (p.kind === "interval") Object.assign(pos, {intervalAxis: axes[p.intervalAxis],
            endPath: this.path(p.end), includeStart: p.includeStart, includeEnd: p.includeEnd});
        if (p.bits?.length) pos.fractionWidthInRecord = this.path(p.bits);
        if (p.bitsFromAttribute?.length) pos.fractionWidthOnAttribute = this.path(p.bitsFromAttribute);
        if (p.vertexMeasures?.length) pos.vertexMeasuresOnAttribute = this.path(p.vertexMeasures);
        if (p.kind === "distance" || (p.kind === "interval" && p.intervalAxis === "distance"))
            pos.distanceScaleToMetres = p.distanceScale;
        if (p.fromAssignmentStart) pos.origin = "Start of the assignment";
        if (p.reverse) pos.stationing = "Reverse";
        const applicability = {whenValidityIsAbsent: s.omittedValidityCovers ? "Covers the host" : "No coverage",
            explicitEmptyValidity: "No coverage", assignmentMeasure: s.assignmentMeasure ? measure(s.assignmentMeasure) : "Same as the anchor measure"};
        if (s.markerTag) Object.assign(applicability, {markerTag: s.markerTag,
            markerSemantics: p.kind === "taggedValidity" ? "Read matching stored validities, one per record" :
                "Expose derived anchors in the public validity view; they do not extend assignment coverage"});
        else applicability.markers = "No marker tag declared";
        const outputs = this.el("div");
        for (const f of s.fields) {
            const out = this.el("div", "", "schema-output");
            const rawLabel = this.el("span", "Raw: ");
            rawLabel.appendChild(this.path(f.path));
            out.append(this.el("strong", f.name), rawLabel);
            if (f.unit) out.appendChild(this.el("span", f.unit, "schema-chip"));
            if (f.codec) out.appendChild(this.codec(layerId, f.codec));
            else out.appendChild(this.el("small", "No named codec", "muted"));
            outputs.appendChild(out);
        }
        body.append(this.group(s.parallel ? "Measurement outputs · source columns" : "Measurement outputs · source fields", outputs));
        const grid = this.el("div", "", "schema-fact-grid");
        for (const [title, facts] of [["Source records", raw], ["Position and sampling", pos],
            ["Applicability and markers", applicability]])
            grid.appendChild(this.group(title, this.ui.properties(facts)));
        body.appendChild(grid);
        body.appendChild(this.ui.disclosure("Query context · not stored fields", this.ui.properties({
            originalVertex: "$pointIndex and $geometryOrdinal identify the original vertex; $pointCount and nullable $heading are available by name.",
            applicableOccurrences: "$attributes exposes the occurrences covering that vertex. Measured values are contextual; they do not add fields to the physical attribute.",
            measurementCandidate: "In shapepoint-attribute scope, $sample.value, $sample.status and $sample.contributors describe one reading and its provenance.",
            candidateIdentity: "$attributeIndex, $fieldName and $candidateIndex distinguish readings, including equal-valued siblings."
        })));
        if (s.attributeTypeId)
            body.appendChild(this.ui.typeNode("Physical attribute payload", s.attributeTypeId, new Set()));
        return body;
    }
)STATUS"
R"STATUS(
    codec(layerId, name, count) {
        return this.lazy(`Codec: ${name}${count == null ? "" : ` · ${count} entries`}`, async () => {
            const params = {view: "codecs", layerId, codec: name};
            const data = await this.ui.request(params);
            const box = this.el("div");
            box.appendChild(this.note(data.tableOnly
                ? "Table only. Unlisted raw codes have no decoded value."
                : `Unlisted numeric codes: raw × ${data.scale} + ${data.offset}.`));
            if (!data.codeCount) return box;
            const form = this.el("form", "", "schema-toolbar");
            const label = this.el("label", "Raw code ");
            const input = this.el("input");
            input.type = "text";
            input.placeholder = "Signed integer";
            input.maxLength = 20;
            label.appendChild(input);
            const submit = this.el("button", "Look up", "button");
            submit.type = "submit";
            const result = this.el("div");
            result.setAttribute("aria-live", "polite");
            let ticket = 0;
            const render = async raw => {
                const current = ++ticket;
                const query = raw ? {...params, raw} : params;
                try {
                    const page = raw ? await this.ui.request(query) : data;
                    const rows = this.el("div");
                    const append = d => {
                        if (d.codes.length) rows.appendChild(this.ui.value(d.codes));
                        else rows.appendChild(this.note("No explicit entry for this raw code."));
                        if (d.nextOffset != null) {
                            const more = this.button("More codes", async () => {
                                more.disabled = true;
                                try {
                                    const next = await this.ui.request({...query, offset: d.nextOffset});
                                    if (current === ticket) { more.remove(); append(next); }
                                } catch (e) { more.disabled = false; more.textContent = `Retry (${e})`; }
                            });
                            rows.appendChild(more);
                        }
                    };
                    append(page);
                    if (current === ticket) result.replaceChildren(rows);
                } catch (e) { if (current === ticket) result.replaceChildren(this.note(String(e))); }
            };
            form.append(label, submit, this.button("Show first codes", () => { input.value = ""; render(""); }));
            form.addEventListener("submit", e => { e.preventDefault(); render(input.value.trim()); });
            box.append(form, result);
            await render("");
            return box;
        }, "schema-declaration-link");
    }

    compositions(rows) {
        const group = this.el("div");
        rows.forEach((parts, i) => {
            group.append(this.el("h5", i ? `Reference alternative ${i}` : "Primary · identifies stored features"),
                this.ui.value(parts));
        });
        if (!rows.length) group.appendChild(this.note("No ID composition declared."));
        return group;
    }

    identityIndex() {
        return this.lazy("Map-wide feature identities", () =>
            this.list({view: "identities"}, id => {
                const scope = id.producers.map(p => p.layerId).join(", ");
                return this.lazy(`${id.name} · ${scope || "Identity only (not produced)"}`, async () => {
                    const result = await this.ui.request({view: "identities", identity: id.name});
                    const box = this.compositions(result.uniqueIdCompositions);
                    box.appendChild(this.incoming(id.name));
                    for (const p of id.producers)
                        if (p.typeId) box.appendChild(this.ui.typeNode(`Produced in ${p.layerId}`, p.typeId, new Set()));
                    return box;
                });
            }, "No feature identities declared."));
    }

    incoming(featureType, layerId) {
        return this.lazy(`${featureType}: declared incoming relations`, async () => {
            const params = {view: "incomingRelations", featureType};
            if (layerId) params.layerId = layerId;
            const incoming = await this.ui.request(params);
            const box = this.el("div");
            box.append(this.note("Reverse lookup of declared forward families, not observed tile relations."),
                this.ui.value(incoming.items));
            if (incoming.undeclaredFeatureLayers)
                box.appendChild(this.note(`${incoming.undeclaredFeatureLayers} feature layer(s) did not declare a relation inventory. Other families may exist.`));
            return box;
        });
    }

    keyIndex(layerId) {
        return this.lazy("Registered schema keys", async () => {
            const box = this.el("div");
            box.appendChild(this.note("These are registered names for artifact-local type IDs, not fields on a feature. A layer can bind the same key differently."));
            const form = this.el("form", "", "schema-toolbar");
            const scope = this.el("select");
            const option = (name, value) => {
                const item = this.el("option", name);
                item.value = value;
                scope.appendChild(item);
            };
            const namespace = this.el("label", "Namespace ");
            namespace.appendChild(scope);
            option("Map-wide", "");
            if (layerId) option(layerId, layerId);
            const label = this.el("label", "Key prefix ");
            const input = this.el("input");
            input.placeholder = "Case-sensitive prefix"; input.maxLength = 4096;
            label.appendChild(input);
            const submit = this.el("button", "Find keys", "button");
            submit.type = "submit";
            const result = this.el("div");
            result.setAttribute("aria-live", "polite");
            let ticket = 0;
            const render = async () => {
                const current = ++ticket;
                const params = {view: "typeKeys"};
                if (scope.value) params.layerId = scope.value;
                if (input.value) params.prefix = input.value;
                result.replaceChildren(this.note("Loading keys..."));
                try {
                    const rows = await this.list(params, k => this.ui.typeNode(k.key, k.typeId, new Set()),
                        "No registered keys match in this namespace.");
                    if (ticket === current) result.replaceChildren(rows);
                } catch (e) { if (ticket === current) result.replaceChildren(this.note(String(e))); }
            };
            scope.addEventListener("change", render);
            form.addEventListener("submit", e => { e.preventDefault(); render(); });
            form.append(namespace, label, submit);
            box.append(form, result);
            await render();
            return box;
        });
    }

    typeLookup(limit) {
        const form = this.el("form", "", "schema-toolbar");
        const label = this.el("label", "Type ID in this artifact ");
        const input = this.el("input");
        input.type = "number"; input.min = "1"; input.max = String(limit); input.required = true;
        label.appendChild(input);
        const open = this.el("button", "Open type", "button");
        open.type = "submit";
        const output = this.el("div");
        form.append(label, open);
        form.addEventListener("submit", e => {
            e.preventDefault();
            if (form.reportValidity()) output.replaceChildren(this.ui.typeNode("Artifact type", input.valueAsNumber, new Set(), true));
        });
        const box = this.el("div");
        box.append(form, output);
        return this.ui.disclosure("Look up a physical or query type by ID", box);
    }

    owners(sites) {
        const body = this.el("div", "", "schema-list");
        body.appendChild(this.note("These names bind this physical attribute to a feature. Measurement rules belong to a binding, not to the shared payload."));
        for (const s of sites) {
            const text = [s.featureLayer, s.featureType, s.layer, s.name].filter(Boolean).join(" / ");
            const row = this.el("div");
            if (s.pointSeriesCount) {
                const params = {view: "pointMeasurements", layerId: s.featureLayer,
                    featureType: s.featureType, attributeLayer: s.layer, attribute: s.name};
                row.appendChild(this.lazy(`${text} · ${s.pointSeriesCount} point series`, () => this.seriesList(params)));
            } else row.appendChild(this.el("p", text + (s.pointSeriesCount === 0 ? " · no point series declared" : ""), "schema-path"));
            if (s.attributeQueryTypeId)
                row.appendChild(this.ui.typeNode("Attribute query context", s.attributeQueryTypeId, new Set()));
            body.appendChild(row);
        }
        return this.ui.disclosure(`Named attribute uses (${sites.length})`, body);
    }
}
)STATUS"
