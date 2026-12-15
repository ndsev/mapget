import {test, expect} from '@playwright/test';

// Opt-in: use a private native server with a real, authorized schema. No tile
// service, frontend bundle, intercepted HTTP responses or checked-in map needed.
const url = process.env.MAPGET_STATUS_REAL_URL;
test('native inventory to measured feature, attribute payload and declared empty feature', async ({page}, testInfo) => {
    test.skip(!url, 'Set MAPGET_STATUS_REAL_URL to a private mapget with a measured feature');
    const base = new URL(url);
    expect(['localhost', '127.0.0.1', '[::1]']).toContain(base.hostname);
    const errors = [], tileCalls = [];
    page.on('pageerror', e => errors.push(e.message));
    page.on('request', r => { if (/^\/(tiles|filter|locate)(\/|$)/.test(new URL(r.url()).pathname)) tileCalls.push(r.url()); });
    const schemas = (await (await page.request.get(new URL('/schemas', base).href)).json()).schemas;
    const source = process.env.MAPGET_STATUS_REAL_MAP;
    const schema = schemas.find(s => (!source || s.consumers.some(c => c.mapId === source)) &&
        s.layers.some(l => l.featureTypes.some(f => f.pointSeriesCount)));
    expect(schema, 'No measured feature in the selected inventory').toBeTruthy();
    const roots = schema.layers.flatMap(l => l.featureTypes.map(f => ({...f, layerId: l.layerId})));
    const root = roots.find(f => f.pointSeriesCount && (!process.env.MAPGET_STATUS_REAL_LAYER ||
        process.env.MAPGET_STATUS_REAL_LAYER === f.layerId));
    expect(root, 'The requested layer has no measured feature').toBeTruthy();
    await page.goto(new URL('/status#schemas', base).href);
    await page.getByLabel('Filter inventory').fill(schema.mapSchemaId);
    await page.getByRole('button', {name: 'Explore', exact: true}).click();
    const navigate = async r => {
        await page.goto(new URL('/status#schemas/' + [schema.mapSchemaId, r.layerId, String(r.typeId)].map(encodeURIComponent).join('/'), base).href);
        await expect(page.locator('#schemaRootTitle')).toHaveText(r.layerId + ' / ' + r.name);
    };
    await navigate(root);
    const panel = page.locator('#schemaContracts');
    await panel.getByText('Browse ' + root.pointSeriesCount + ' point series · ' + root.name, {exact: true}).click();
    const cards = panel.locator('.schema-series');
    await expect(cards).toHaveCount(Math.min(32, root.pointSeriesCount));
    const first = cards.first();
    await first.locator(':scope > summary').click();
    await expect(first.getByRole('heading', {name: 'Position and sampling'})).toBeVisible();
    await expect(first.getByRole('heading', {name: 'Applicability and markers'})).toBeVisible();
    const output = first.locator('.schema-output');
    await expect(output.first()).toBeVisible();
    const payload = first.locator('summary').filter({hasText: 'Physical attribute payload'});
    if (await payload.count()) {
        await payload.click();
        await expect(first.getByText(/^Named attribute uses \(/).first()).toBeVisible();
        await payload.click();
    }
    await first.scrollIntoViewIfNeeded();
    await testInfo.attach('measurement', {body: await page.screenshot(), contentType: 'image/png'});
    await page.getByLabel('Find in root', {exact: true}).fill('pointMeasurements');
    await page.getByRole('button', {name: 'Find', exact: true}).click();
    await expect(panel.locator('.schema-series')).toHaveCount(Math.min(32, root.pointSeriesCount));
    const empty = roots.find(f => f.pointSeriesCount === 0);
    if (empty) {
        await navigate(empty);
        await expect(panel).toContainText('No point series declared for ' + empty.name);
    }
    expect(errors).toEqual([]);
    expect(tileCalls).toEqual([]);
});
